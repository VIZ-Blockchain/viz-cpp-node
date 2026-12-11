#include <graphene/plugins/snapshot/plugin.hpp>
#include <graphene/plugins/snapshot/snapshot_floor.hpp>
#include <graphene/plugins/snapshot/snapshot_types.hpp>
#include <graphene/plugins/snapshot/snapshot_serializer.hpp>
#include <graphene/plugins/validator/validator.hpp>
#include <graphene/plugins/p2p/p2p_plugin.hpp>
#include <graphene/plugins/chain/plugin.hpp>

#include <graphene/chain/database.hpp>
#include <graphene/chain/global_property_object.hpp>
#include <graphene/chain/account_object.hpp>
#include <graphene/chain/validator_objects.hpp>
#include <graphene/chain/content_object.hpp>
#include <graphene/chain/chain_objects.hpp>
#include <graphene/chain/block_summary_object.hpp>
#include <graphene/chain/transaction_object.hpp>
#include <graphene/chain/proposal_object.hpp>
#include <graphene/chain/committee_objects.hpp>
#include <graphene/chain/invite_objects.hpp>
#include <graphene/chain/paid_subscription_objects.hpp>
#include <graphene/chain/pm_objects.hpp>
#include <graphene/chain/agent_objects.hpp>
#include <graphene/chain/key_history_objects.hpp>
#include <graphene/chain/pm_meta_object.hpp>
#include <graphene/chain/hardfork.hpp>

#include <fc/io/raw.hpp>
#include <fc/io/json.hpp>
#include <fc/crypto/sha256.hpp>
#include <fc/compress/zlib.hpp>
#include <fc/network/tcp_socket.hpp>
#include <fc/network/ip.hpp>
#include <fc/network/resolve.hpp>
#include <fc/thread/thread.hpp>
#include <fc/thread/mutex.hpp>
#include <fc/thread/scoped_lock.hpp>
#include <fc/thread/future.hpp>

#include <boost/filesystem.hpp>
#include <boost/asio.hpp>
#include <fstream>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <limits>

// malloc_trim is glibc-only; guarded so the Windows/MinGW build keeps compiling.
#if defined(__GLIBC__)
#include <malloc.h>
#include <unistd.h>
#endif
#include <set>
#include <map>
#include <algorithm>
#include <atomic>
#include <tuple>
#include <functional>
#include <thread>
#include <chrono>

#ifndef _WIN32
#include <unistd.h>
#include <fcntl.h>
#endif

// ANSI escape codes for colored console logging
#define SNAP_LOG_YELLOW "\033[93m"
#define SNAP_LOG_RESET "\033[0m"

namespace graphene { namespace plugins { namespace snapshot {

using namespace graphene::chain;
using graphene::protocol::signed_block;

/**
 * A snapshot was refused because it would rewind our final state.
 *
 * Declared here, not in snapshot_floor.hpp, to keep that header dependency-free:
 * the guard test compiles the header alone with plain g++ (no fc, no submodules).
 *
 * A distinct type on purpose: the import callers treat "load_snapshot threw" as
 * "the state is corrupt, wipe it and restart". That is wrong for a refusal — the
 * refusal writes nothing, the file is just older than what we have.
 *
 * What "the caller keeps the state" actually means depends on the path, and only
 * two of them still hold a state at this point (measured 01.11.2026):
 *   - hot reload (stalled-sync): the DB was not rebuilt, floor > 0, state is kept;
 *   - --snapshot (non-recovery): the import is SKIPPED earlier when shared_memory
 *     already has state, so the callback is only reached on an empty node;
 *   - --replay-from-snapshot: chain::plugin::do_snapshot_load() calls
 *     db.open_from_snapshot() BEFORE this callback, and that function wipes shared
 *     memory unconditionally — the floor is 0 by the time we look, so the guard
 *     cannot fire and "keeping existing state" would be a lie.
 * Hence the handler measures the floor instead of promising a state.
 */
FC_DECLARE_EXCEPTION(snapshot_rewind_refused, 3030000,
                     "Refusing to import a snapshot that would rewind final state")

/**
 * The import failed AFTER the database was cleared.
 *
 * A distinct type on purpose, and the distinction is the whole point: an import refuses
 * for many reasons that write nothing (bad header, checksum, chain id, an older file),
 * and on those the caller may keep the state and carry on. But the import first CLEARS
 * every multi-instance index, so a failure from that point on leaves a partial state —
 * and a node that resumes block processing on it is a node that will produce a fork, or
 * die later on a duplicate id, with nothing in the log saying which step did it.
 * Mainnet 31.10.2026: `import failed` then "we keep running" is exactly how one node
 * drifted into a minority fork.
 *
 * The callers that can restart (startup load, P2P sync) wipe and retry — that is right
 * for this type. The hot-reload path (stalled-sync recovery) must NOT resume P2P on it
 * and must stop the node instead.
 */
FC_DECLARE_EXCEPTION(snapshot_import_left_partial_state, 3030001,
                     "Snapshot import failed after the database was cleared")

// ANSI color codes for console log messages
#define CLOG_GREEN  "\033[92m"   // snapshot export
#define CLOG_ORANGE "\033[33m"   // snapshot import
#define CLOG_YELLOW "\033[93m"   // snapshot serving / P2P transfer
#define CLOG_RED    "\033[91m"   // critical errors
#define CLOG_RESET  "\033[0m"

/**
 * Hand the pages freed by a snapshot export back to the OS.
 *
 * WHY THIS EXISTS. Freeing the state tree (hundreds of thousands of small objects) leaves glibc
 * arenas fragmented: the memory IS free, but no arena end is wholly free, so the periodic
 * malloc_trim(0) in the webserver returns nothing and RSS stays at the peak. Measured on the
 * testnet stand 20.11.2026: anon 289 MB -> 2 549 MB peak -> 1 685 MB and flat for 30+ minutes,
 * ten 128 MB anonymous regions fully resident, while `heap trim: released ...` never appeared.
 * Trimming right after the export, when we know exactly what was just freed, is the local fix.
 *
 * Platform guard: malloc_trim is glibc-only, and an unguarded call broke the Windows build
 * before (see the heap-trim guard in webserver_plugin.cpp). On other platforms this is a no-op
 * that says so once, instead of pretending the trim happened.
 */
static void release_snapshot_heap(const char* stage) {
#if defined(__GLIBC__)
    auto rss_kb = []() -> long {
        std::ifstream f("/proc/self/statm");
        long total = 0, resident = 0;
        if (!(f >> total >> resident)) return -1;
        return resident * (sysconf(_SC_PAGESIZE) / 1024);
    };
    const long before = rss_kb();
    malloc_trim(0);
    const long after = rss_kb();
    if (before < 0 || after < 0) return;
    const long released_kb = before - after;
    if (released_kb < 16 * 1024) return;   // below this the line is noise
    ilog(CLOG_GREEN "Snapshot: ${stage} released ${mb} MiB to the OS (rss ${a} -> ${b} MiB)" CLOG_RESET,
         ("stage", stage)("mb", released_kb / 1024)("a", before / 1024)("b", after / 1024));
#else
    (void)stage;
#endif
}

// ============================================================================
// Import helpers: read individual fields from variant into chainbase objects
// ============================================================================

namespace detail {

/// Bytes to serve for one snapshot_data_request. The client names both numbers: an offset
/// past the end used to wrap the subtraction, and the size had no cap (one request cost
/// ~4 GB). Clients ask for 1 MB and advance by what they receive.
inline uint32_t snapshot_chunk_length(uint64_t offset, uint32_t chunk_size, uint64_t file_size) {
    FC_ASSERT(offset <= file_size, "Snapshot chunk offset ${o} is past the end (${s})",
              ("o", offset)("s", file_size));
    return static_cast<uint32_t>(std::min<uint64_t>({chunk_size, uint64_t(1048576), file_size - offset}));
}

/// max(head, LIB) — the newest state this node already considers final.
/// Returns 0 when the head cannot be read (a state-less node), which callers treat
/// as "no floor": see snapshot_ahead_of_floor().
inline uint32_t read_own_snapshot_floor(graphene::chain::database& db) {
    uint32_t floor = 0;
    try {
        db.with_weak_read_lock([&]() {
            floor = db.head_block_num();
            floor = std::max<uint32_t>(floor,
                db.get_dynamic_global_properties().last_irreversible_block_num);
        });
    } catch (const fc::exception &e) {
        wlog("Could not read own head/LIB: ${e}", ("e", e.to_detail_string()));
    } catch (const std::exception &e) {
        wlog("Could not read own head/LIB: ${e}", ("e", e.what()));
    }
    return floor;
}

/// Copy a string from variant into a shared_string
inline void set_shared_string(shared_string& dst, const fc::variant& v) {
    auto s = v.as_string();
    dst.assign(s.begin(), s.end());
}

/// Copy bytes from variant into a buffer_type
inline void set_buffer(buffer_type& dst, const fc::variant& v) {
    auto vec = v.as<std::vector<char>>();
    dst.resize(vec.size());
    if (!vec.empty()) {
        memcpy(dst.data(), vec.data(), vec.size());
    }
}

/// Copy a shared_authority from variant
inline void set_shared_authority(shared_authority& dst, const fc::variant& v) {
    auto auth = v.as<graphene::protocol::authority>();
    dst.weight_threshold = auth.weight_threshold;
    // Clear and copy account_auths
    dst.account_auths.clear();
    for (auto& p : auth.account_auths) {
        dst.account_auths.insert(p);
    }
    // Clear and copy key_auths
    dst.key_auths.clear();
    for (auto& p : auth.key_auths) {
        dst.key_auths.insert(p);
    }
}

/// Rename old witness→validator field names in a chain_properties variant for
/// backward compatibility with snapshots created before the terminology rename.
inline fc::variant patch_chain_props_variant(fc::variant v) {
    if (!v.is_object()) return v;
    fc::mutable_variant_object mvo(v.get_object());
    static const std::pair<const char*, const char*> aliases[] = {
        {"inflation_witness_percent",    "inflation_validator_percent"},
        {"witness_miss_penalty_percent", "validator_miss_penalty_percent"},
        {"witness_miss_penalty_duration","validator_miss_penalty_duration"},
        {"witness_declaration_fee",      "validator_declaration_fee"},
    };
    for (auto& kv : aliases) {
        if (mvo.find(kv.first) != mvo.end() && mvo.find(kv.second) == mvo.end())
            mvo.set(kv.second, mvo[kv.first]);
    }
    return fc::variant(std::move(mvo));
}

/// Generic import: convert object to variant, then apply fields via from_variant
/// This works for objects without shared_string/buffer_type members.
template<typename ObjectType, typename IndexType>
uint32_t import_objects_generic(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;

    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();

        // Set next_id to match the snapshot ID
        auto& mutable_idx = db.get_mutable_index<IndexType>();
        mutable_idx.set_next_id(typename ObjectType::id_type(id_val));

        db.create<ObjectType>([&](ObjectType& obj) {
            // obj.id is already set by chainbase to id_val
            // Copy remaining fields from variant
            // We use the reflector to iterate fields
            fc::from_variant(v, obj);
        });
        ++count;
    }
    return count;
}

// ── Cursor integrity: the id a create() will hand out must be above every stored id ──
//
// chainbase keeps a per-index cursor (`next_id`) and emplace() assigns it, then increments.
// Snapshot import sets that cursor to each object's id BEFORE create() (it has to: create()
// assigns whatever the cursor says, and the snapshot must keep its ids), which is correct only
// while the ids in the snapshot are strictly ascending. When they are not — a reordered array,
// a duplicate, a section written by an older exporter — the loop ends with the cursor BELOW
// the highest id it just stored, and nothing complains at import time: the next create() either
// collides (uniqueness violation, the node dies later with no reference to the import) or, worse,
// overwrites an object that came from the snapshot with a different one.
// Measured 31.10.2026 on cryptobot: import died on a duplicate id at 17:39:42Z, and the same
// node had produced a minority fork an hour earlier.
//
// The check is `next > max(id)`, not `next == max(id)+1`: removing the highest-id object is a
// legal operation that leaves the cursor above max, and a chain that deletes a proposal must
// not be refused for it. What must never happen is a cursor AT or BELOW a stored id.
template<typename IndexType>
void verify_index_cursor(graphene::chain::database& db, const char* name, const char* when) {
    if (!db.has_index<IndexType>())
        return;   // index not registered in this build/plugin set
    int64_t max_id = -1;
    {
        const auto& idx = db.get_index<IndexType>().indices();
        for (auto itr = idx.begin(); itr != idx.end(); ++itr) {
            const int64_t id = int64_t(itr->id._id);
            if (id > max_id) max_id = id;
        }
    }
    const int64_t next = int64_t(db.get_index<IndexType>().next_id()._id);
    FC_ASSERT(next > max_id,
        "State integrity (${w}): index ${n} holds an object with id ${max}, but its cursor is "
        "next_id=${next}. The next create() would reuse an id that is already in the state${dup}, "
        "so this database is refused: an import that leaves the cursor behind its own objects "
        "means the state was written out of order.",
        ("w", when)("n", name)("max", max_id)("next", next)
        ("dup", next == max_id ? std::string(" (it is exactly the highest id)") : std::string("")));
}

/// Every index the chain registers.
template<typename Visitor>
void for_each_chain_index(Visitor& v) {
    v.template on_index<account_authority_index>("account_authority");
    v.template on_index<account_index>("account");
    v.template on_index<account_metadata_index>("account_metadata");
    v.template on_index<account_recovery_request_index>("account_recovery_request");
    v.template on_index<agent_permission_index>("agent_permission");
    v.template on_index<award_shares_expire_index>("award_shares_expire");
    v.template on_index<block_summary_index>("block_summary");
    v.template on_index<change_recovery_account_request_index>("change_recovery_account_request");
    v.template on_index<committee_request_index>("committee_request");
    v.template on_index<committee_vote_index>("committee_vote");
    v.template on_index<content_index>("content");
    v.template on_index<content_type_index>("content_type");
    v.template on_index<content_vote_index>("content_vote");
    v.template on_index<escrow_index>("escrow");
    v.template on_index<fix_vesting_delegation_index>("fix_vesting_delegation");
    v.template on_index<invite_index>("invite");
    v.template on_index<key_history_index>("key_history");
    v.template on_index<master_authority_history_index>("master_authority_history");
    v.template on_index<paid_subscribe_index>("paid_subscribe");
    v.template on_index<paid_subscription_index>("paid_subscription");
    v.template on_index<pm_bet_index>("pm_bet");
    v.template on_index<pm_commit_index>("pm_commit");
    v.template on_index<pm_creator_ban_index>("pm_creator_ban");
    v.template on_index<pm_deferred_claim_index>("pm_deferred_claim");
    v.template on_index<pm_dispute_index>("pm_dispute");
    v.template on_index<pm_dispute_vote_index>("pm_dispute_vote");
    v.template on_index<pm_lazy_allocation_index>("pm_lazy_allocation");
    v.template on_index<pm_lazy_deposit_index>("pm_lazy_deposit");
    v.template on_index<pm_lazy_pool_index>("pm_lazy_pool");
    v.template on_index<pm_lazy_withdraw_request_index>("pm_lazy_withdraw_request");
    v.template on_index<pm_leverage_position_index>("pm_leverage_position");
    v.template on_index<pm_liquidity_index>("pm_liquidity");
    v.template on_index<pm_market_index>("pm_market");
    v.template on_index<pm_market_meta_index>("pm_market_meta");
    v.template on_index<pm_oracle_index>("pm_oracle");
    v.template on_index<pm_outcome_index>("pm_outcome");
    v.template on_index<pm_settlement_index>("pm_settlement");
    v.template on_index<proposal_index>("proposal");
    v.template on_index<required_approval_index>("required_approval");
    v.template on_index<transaction_index>("transaction");
    v.template on_index<validator_confirmation_index>("validator_confirmation");
    v.template on_index<validator_index>("validator");
    v.template on_index<validator_penalty_expire_index>("validator_penalty_expire");
    v.template on_index<validator_vote_index>("validator_vote");
    v.template on_index<vesting_delegation_expiration_index>("vesting_delegation_expiration");
    v.template on_index<vesting_delegation_index>("vesting_delegation");
    v.template on_index<withdraw_vesting_route_index>("withdraw_vesting_route");
}

struct index_cursor_verifier {
    graphene::chain::database& db;
    const char* when;
    template<typename IndexType> void on_index(const char* name) { verify_index_cursor<IndexType>(db, name, when); }
};

/// For the two moments that can leave a cursor behind: after a snapshot import, and when an
/// existing database is opened.
void verify_all_index_cursors(graphene::chain::database& db, const char* when) {
    index_cursor_verifier v{db, when};
    for_each_chain_index(v);
}

// The cursors travel in the snapshot too. Import can only rebuild a cursor as "highest stored
// id + 1", and that is lower than the real one whenever the newest objects of an index were
// removed before the snapshot (a finalized prediction market and its bets are). The next
// create() then hands out an id the rest of the network has already used up, and operations
// that address an object by its id (pm_*: market_id, bet_id, ...) mean a different object
// on the imported node than on a replayed one.
struct index_cursor_exporter {
    graphene::chain::database& db;
    fc::mutable_variant_object out;
    template<typename IndexType> void on_index(const char* name) {
        if (db.has_index<IndexType>())
            out(name, int64_t(db.get_index<IndexType>().next_id()._id));
    }
};

/// Sets every cursor the map names. An exporter writes an entry for every index it has, and
/// every node has every chain index, so the map of this format (SNAPSHOT_FORMAT_VERSION 1)
/// names them all, empty ones included: an empty index still has a cursor to carry. An index
/// without an entry means the map is incomplete; it is collected in `missing` and the caller
/// refuses the import. An index added to the chain later needs a new format version to be
/// told apart here from a damaged map.
///
/// The one exception is pm_market_meta: the prediction_market_api plugin registers it, so an
/// exporter running without that plugin has neither the entry nor the objects. Its entry may
/// be absent while the index is empty here; its ids are node-local, no operation names one.
/// A value at or below a stored id is refused later by verify_all_index_cursors.
struct index_cursor_restorer {
    graphene::chain::database& db;
    const fc::variant_object& cursors;
    std::vector<std::string> missing;
    template<typename IndexType> void on_index(const char* name) {
        if (!db.has_index<IndexType>()) return;
        if (!cursors.contains(name)) {
            const bool plugin_index = std::is_same<IndexType, pm_market_meta_index>::value;
            if (!plugin_index || !db.get_index<IndexType>().indices().empty()) missing.emplace_back(name);
            return;
        }
        db.get_mutable_index<IndexType>().set_next_id(
            typename IndexType::value_type::id_type(cursors[name].as_int64()));
    }
};

/// Path of the on-disk marker that says "the state was cleared and the import did not finish".
inline fc::path partial_state_marker() {
    return appbase::app().data_dir() / "state-partial.marker";
}

/// Record that the state on disk is known to be partial. The chainbase file keeps whatever the
/// failed import wrote, so a plain restart would open half a state and look healthy — the only
/// thing that distinguishes it from a complete one is this marker, written before the caller
/// stops the process.
inline void mark_partial_state() {
    try {
        std::ofstream out(partial_state_marker().string(), std::ios::trunc);
        out << "snapshot import failed after the state was cleared at "
            << fc::time_point_sec(fc::time_point::now()).to_iso_string() << "\n";
        std::cerr << "   Wrote partial-state marker: " << partial_state_marker().string() << "\n";
    } catch (...) {
        // Best effort: refusing to stop is worse than a missing marker.
    }
}

/// A successful import makes the state complete again, so the marker must go.
inline void clear_partial_state_marker() {
    try {
        if (fc::exists(partial_state_marker()))
            fc::remove(partial_state_marker());
    } catch (...) {}
}

// ============================================================================
// Specialized import functions for objects with shared_string/buffer members
// ============================================================================

inline uint32_t import_dynamic_global_properties(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    // There should be exactly one
    FC_ASSERT(arr.size() == 1, "Expected exactly 1 dynamic_global_property_object");
    const auto& v = arr[0];

    // This is special: the object already exists from init_genesis
    // So we modify it instead of creating it
    const auto& dgpo = db.get<dynamic_global_property_object>();
    db.modify(dgpo, [&](dynamic_global_property_object& obj) {
        obj.head_block_number = v["head_block_number"].as_uint64();
        obj.head_block_id = v["head_block_id"].as<block_id_type>();
        obj.genesis_time = v["genesis_time"].as<fc::time_point_sec>();
        obj.time = v["time"].as<fc::time_point_sec>();
        obj.current_validator = v.get_object().contains("current_validator")
            ? v["current_validator"].as<account_name_type>()
            : v["current_witness"].as<account_name_type>();
        obj.committee_fund = v["committee_fund"].as<asset>();
        obj.committee_requests = v["committee_requests"].as_uint64();
        obj.current_supply = v["current_supply"].as<asset>();
        obj.total_vesting_fund = v["total_vesting_fund"].as<asset>();
        obj.total_vesting_shares = v["total_vesting_shares"].as<asset>();
        obj.total_reward_fund = v["total_reward_fund"].as<asset>();
        obj.total_reward_shares = v["total_reward_shares"].as<fc::uint128_t>();
        obj.average_block_size = v["average_block_size"].as_uint64();
        obj.maximum_block_size = v["maximum_block_size"].as_uint64();
        obj.current_aslot = v["current_aslot"].as_uint64();
        obj.recent_slots_filled = v["recent_slots_filled"].as<fc::uint128_t>();
        obj.participation_count = static_cast<uint8_t>(v["participation_count"].as_uint64());
        obj.last_irreversible_block_num = v["last_irreversible_block_num"].as_uint64();
        obj.last_irreversible_block_id = v["last_irreversible_block_id"].as<block_id_type>();
        obj.last_irreversible_block_ref_num = static_cast<uint16_t>(v["last_irreversible_block_ref_num"].as_uint64());
        obj.last_irreversible_block_ref_prefix = v["last_irreversible_block_ref_prefix"].as_uint64();
        obj.max_virtual_bandwidth = v["max_virtual_bandwidth"].as_uint64();
        obj.current_reserve_ratio = v["current_reserve_ratio"].as_uint64();
        obj.vote_regeneration_per_day = v["vote_regeneration_per_day"].as_uint64();
        obj.bandwidth_reserve_candidates = v["bandwidth_reserve_candidates"].as_uint64();
        obj.inflation_calc_block_num = v["inflation_calc_block_num"].as_uint64();
        // Accept both old and new key names for backward compat with pre-rename snapshots
        obj.inflation_validator_percent = static_cast<int16_t>(
            v.get_object().contains("inflation_validator_percent")
                ? v["inflation_validator_percent"].as_int64()
                : v["inflation_witness_percent"].as_int64()
        );
        obj.inflation_ratio = static_cast<int16_t>(v["inflation_ratio"].as_int64());

        // HF12: forward-compatible handling of emergency consensus fields
        if (v.get_object().contains("emergency_consensus_active")) {
            obj.emergency_consensus_active = v["emergency_consensus_active"].as_bool();
        } else {
            obj.emergency_consensus_active = false;
        }
        if (v.get_object().contains("emergency_consensus_start_block")) {
            obj.emergency_consensus_start_block = v["emergency_consensus_start_block"].as_uint64();
        } else {
            obj.emergency_consensus_start_block = 0;
        }
        // HF17: schedule size measured on entry into emergency. Absent in pre-HF17 snapshots,
        // and 0 is exactly "not measured" — the threshold then answers with the legacy
        // full-schedule quorum, so a node restored from an old snapshot agrees with the network.
        obj.emergency_schedule_size_on_entry = v.get_object().contains("emergency_schedule_size_on_entry")
            ? static_cast<uint32_t>(v["emergency_schedule_size_on_entry"].as_uint64()) : 0;
        // #432 §6 batch-executor cursors. Losing them would only cost one idle re-walk of an
        // already-executed epoch (executed rows are skipped by status), but carrying them keeps
        // a restored node byte-identical to the one it was snapshotted from.
        obj.pm_batch_settle_cursor = v.get_object().contains("pm_batch_settle_cursor")
            ? v["pm_batch_settle_cursor"].as_uint64() : 0;
        obj.pm_batch_settle_bet_cursor = v.get_object().contains("pm_batch_settle_bet_cursor")
            ? v["pm_batch_settle_bet_cursor"].as_uint64() : 0;
        // HF16 slot switch point; absent in pre-HF16 snapshots = not switched yet.
        obj.round_anchor_time = v.get_object().contains("round_anchor_time")
            ? v["round_anchor_time"].as<fc::time_point_sec>() : fc::time_point_sec();
        obj.round_anchor_round = v.get_object().contains("round_anchor_round")
            ? v["round_anchor_round"].as<uint32_t>() : 0;
        // PM one-time seed flags. Export is reflection-based and carries them;
        // without these lines a restored node re-seeds on its first block and its
        // own later snapshots disagree with the network. Absent or null = not seeded.
        obj.pm_frozen_counters_seeded = v.get_object().contains("pm_frozen_counters_seeded")
            && !v["pm_frozen_counters_seeded"].is_null() && v["pm_frozen_counters_seeded"].as_bool();
        obj.pm_frozen_counters_reseeded_v1 = v.get_object().contains("pm_frozen_counters_reseeded_v1")
            && !v["pm_frozen_counters_reseeded_v1"].is_null() && v["pm_frozen_counters_reseeded_v1"].as_bool();
        obj.pm_active_markets_seeded = v.get_object().contains("pm_active_markets_seeded")
            && !v["pm_active_markets_seeded"].is_null() && v["pm_active_markets_seeded"].as_bool();
        obj.pm_oracle_gauges_seeded = v.get_object().contains("pm_oracle_gauges_seeded")
            && !v["pm_oracle_gauges_seeded"].is_null() && v["pm_oracle_gauges_seeded"].as_bool();
    });
    return 1;
}

inline uint32_t import_accounts(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<account_index>();
        mutable_idx.set_next_id(account_id_type(id_val));

        db.create<account_object>([&](account_object& obj) {
            fc::from_variant(v, obj);
            // backward compat: old snapshots used "witnesses_voted_for"
            if (obj.validators_voted_for == 0 && v.get_object().contains("witnesses_voted_for"))
                obj.validators_voted_for = v["witnesses_voted_for"].as<uint16_t>();
        });
        ++count;
    }
    return count;
}

inline uint32_t import_account_authorities(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<account_authority_index>();
        mutable_idx.set_next_id(account_authority_id_type(id_val));

        db.create<account_authority_object>([&](account_authority_object& obj) {
            obj.account = v["account"].as<account_name_type>();
            detail::set_shared_authority(obj.master, v["master"]);
            detail::set_shared_authority(obj.active, v["active"]);
            detail::set_shared_authority(obj.regular, v["regular"]);
            obj.last_master_update = v["last_master_update"].as<fc::time_point_sec>();
        });
        ++count;
    }
    return count;
}

inline uint32_t import_validators(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<validator_index>();
        mutable_idx.set_next_id(validator_id_type(id_val));

        db.create<validator_object>([&](validator_object& obj) {
            obj.owner = v["owner"].as<account_name_type>();
            obj.created = v["created"].as<fc::time_point_sec>();
            detail::set_shared_string(obj.url, v["url"]);
            obj.total_missed = v["total_missed"].as_uint64();
            obj.last_aslot = v["last_aslot"].as_uint64();
            obj.last_confirmed_block_num = v["last_confirmed_block_num"].as_uint64();
            obj.current_run = v["current_run"].as_uint64();
            obj.last_supported_block_num = v["last_supported_block_num"].as_uint64();
            obj.signing_key = v["signing_key"].as<graphene::protocol::public_key_type>();
            obj.props = detail::patch_chain_props_variant(v["props"]).as<chain_properties>();
            obj.votes = v["votes"].as<share_type>();
            obj.penalty_percent = v["penalty_percent"].as_uint64();
            obj.counted_votes = v["counted_votes"].as<share_type>();
            obj.schedule = v["schedule"].as<validator_object::validator_schedule_type>();
            obj.virtual_last_update = v["virtual_last_update"].as<fc::uint128_t>();
            obj.virtual_position = v["virtual_position"].as<fc::uint128_t>();
            obj.virtual_scheduled_time = v["virtual_scheduled_time"].as<fc::uint128_t>();
            obj.last_work = v["last_work"].as<graphene::protocol::digest_type>();
            obj.running_version = v["running_version"].as<graphene::protocol::version>();
            obj.hardfork_version_vote = v["hardfork_version_vote"].as<graphene::protocol::hardfork_version>();
            obj.hardfork_time_vote = v["hardfork_time_vote"].as<fc::time_point_sec>();
            // HF13: validator reward sharing (default 0 for pre-HF13 snapshots)
            if (v.get_object().contains("sharing_rate"))
                obj.sharing_rate = static_cast<uint16_t>(v["sharing_rate"].as_uint64());
            if (v.get_object().contains("pending_stakeholder_reward"))
                obj.pending_stakeholder_reward = v["pending_stakeholder_reward"].as<share_type>();
            // HF16 QC: default 0 for older snapshots
            if (v.get_object().contains("last_equivocation_round"))
                obj.last_equivocation_round = static_cast<uint32_t>(v["last_equivocation_round"].as_uint64());
        });
        ++count;
    }
    return count;
}

inline uint32_t import_contents(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<content_index>();
        mutable_idx.set_next_id(content_id_type(id_val));

        db.create<content_object>([&](content_object& obj) {
            obj.parent_author = v["parent_author"].as<account_name_type>();
            detail::set_shared_string(obj.parent_permlink, v["parent_permlink"]);
            obj.author = v["author"].as<account_name_type>();
            detail::set_shared_string(obj.permlink, v["permlink"]);
            obj.last_update = v["last_update"].as<fc::time_point_sec>();
            obj.created = v["created"].as<fc::time_point_sec>();
            obj.active = v["active"].as<fc::time_point_sec>();
            obj.last_payout = v["last_payout"].as<fc::time_point_sec>();
            obj.depth = static_cast<uint16_t>(v["depth"].as_uint64());
            obj.children = v["children"].as_uint64();
            obj.children_rshares = v["children_rshares"].as<fc::uint128_t>();
            obj.net_rshares = v["net_rshares"].as<share_type>();
            obj.abs_rshares = v["abs_rshares"].as<share_type>();
            obj.vote_rshares = v["vote_rshares"].as<share_type>();
            obj.cashout_time = v["cashout_time"].as<fc::time_point_sec>();
            obj.total_vote_weight = v["total_vote_weight"].as_uint64();
            obj.curation_percent = static_cast<int16_t>(v["curation_percent"].as_int64());
            obj.consensus_curation_percent = static_cast<int16_t>(v["consensus_curation_percent"].as_int64());
            obj.payout_value = v["payout_value"].as<asset>();
            obj.shares_payout_value = v["shares_payout_value"].as<asset>();
            obj.curator_payout_value = v["curator_payout_value"].as<asset>();
            obj.beneficiary_payout_value = v["beneficiary_payout_value"].as<asset>();
            obj.author_rewards = v["author_rewards"].as<share_type>();
            obj.net_votes = v["net_votes"].as_int64();
            obj.root_content = v["root_content"].as<content_id_type>();
            auto beneficiaries = v["beneficiaries"].as<std::vector<graphene::protocol::beneficiary_route_type>>();
            obj.beneficiaries.resize(beneficiaries.size());
            for (size_t i = 0; i < beneficiaries.size(); ++i) {
                obj.beneficiaries[i] = beneficiaries[i];
            }
        });
        ++count;
    }
    return count;
}

inline uint32_t import_content_types(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<content_type_index>();
        mutable_idx.set_next_id(content_type_id_type(id_val));

        db.create<content_type_object>([&](content_type_object& obj) {
            obj.content = v["content"].as<content_id_type>();
            detail::set_shared_string(obj.title, v["title"]);
            detail::set_shared_string(obj.body, v["body"]);
            detail::set_shared_string(obj.json_metadata, v["json_metadata"]);
        });
        ++count;
    }
    return count;
}

inline uint32_t import_content_votes(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<content_vote_index>();
        mutable_idx.set_next_id(content_vote_id_type(id_val));

        db.create<content_vote_object>([&](content_vote_object& obj) {
            obj.voter = v["voter"].as<account_id_type>();
            obj.content = v["content"].as<content_id_type>();
            obj.weight = v["weight"].as_uint64();
            obj.rshares = v["rshares"].as_int64();
            obj.vote_percent = static_cast<int16_t>(v["vote_percent"].as_int64());
            obj.last_update = v["last_update"].as<fc::time_point_sec>();
            obj.num_changes = static_cast<int8_t>(v["num_changes"].as_int64());
        });
        ++count;
    }
    return count;
}

inline uint32_t import_validator_votes(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<validator_vote_index>();
        mutable_idx.set_next_id(validator_vote_id_type(id_val));

        db.create<validator_vote_object>([&](validator_vote_object& obj) {
            // backward compat: old snapshots used "witness" field name
            if (v.get_object().contains("validator"))
                obj.validator = v["validator"].as<validator_id_type>();
            else if (v.get_object().contains("witness"))
                obj.validator = v["witness"].as<validator_id_type>();
            obj.account = v["account"].as<account_id_type>();
            // HF13: flash-voter protection (default 0 for pre-HF13 snapshots)
            if (v.get_object().contains("vote_created_block"))
                obj.vote_created_block = static_cast<uint32_t>(v["vote_created_block"].as_uint64());
        });
        ++count;
    }
    return count;
}

inline uint32_t import_validator_schedule(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    FC_ASSERT(arr.size() == 1, "Expected exactly 1 validator_schedule_object");
    const auto& v_raw = arr[0];

    // Patch old field names for backward compat with pre-rename snapshots
    fc::mutable_variant_object v(v_raw.get_object());
    if (v.find("current_shuffled_witnesses") != v.end() && v.find("current_shuffled_validators") == v.end())
        v.set("current_shuffled_validators", v["current_shuffled_witnesses"]);
    if (v.find("num_scheduled_witnesses") != v.end() && v.find("num_scheduled_validators") == v.end())
        v.set("num_scheduled_validators", v["num_scheduled_witnesses"]);
    if (v.find("median_props") != v.end())
        v.set("median_props", detail::patch_chain_props_variant(v["median_props"]));

    const auto& wso = db.get<validator_schedule_object>();
    db.modify(wso, [&](validator_schedule_object& obj) {
        fc::from_variant(fc::variant(v), obj);
    });
    return 1;
}

inline uint32_t import_hardfork_property(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    FC_ASSERT(arr.size() == 1, "Expected exactly 1 hardfork_property_object");
    const auto& v = arr[0];

    const auto& hpo = db.get<hardfork_property_object>();
    db.modify(hpo, [&](hardfork_property_object& obj) {
        auto hf_vec = v["processed_hardforks"].as<std::vector<fc::time_point_sec>>();
        obj.processed_hardforks.clear();
        for (const auto& t : hf_vec) {
            obj.processed_hardforks.push_back(t);
        }
        obj.last_hardfork = v["last_hardfork"].as_uint64();
        obj.current_hardfork_version = v["current_hardfork_version"].as<graphene::protocol::hardfork_version>();
        obj.next_hardfork = v["next_hardfork"].as<graphene::protocol::hardfork_version>();
        obj.next_hardfork_time = v["next_hardfork_time"].as<fc::time_point_sec>();
    });
    return 1;
}

inline uint32_t import_block_summaries(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        // block_summary objects are pre-created in init_genesis (65536 of them)
        // So we modify existing ones
        block_summary_id_type bsid(id_val);
        const auto* existing = db.find<block_summary_object>(bsid);
        if (existing) {
            db.modify(*existing, [&](block_summary_object& obj) {
                obj.block_id = v["block_id"].as<block_id_type>();
            });
        } else {
            auto& mutable_idx = db.get_mutable_index<block_summary_index>();
            mutable_idx.set_next_id(block_summary_id_type(id_val));
            db.create<block_summary_object>([&](block_summary_object& obj) {
                obj.block_id = v["block_id"].as<block_id_type>();
            });
        }
        ++count;
    }
    return count;
}

inline uint32_t import_transactions(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<transaction_index>();
        mutable_idx.set_next_id(transaction_object_id_type(id_val));

        db.create<transaction_object>([&](transaction_object& obj) {
            auto packed = v["packed_trx"].as<std::vector<char>>();
            obj.packed_trx.resize(packed.size());
            if (!packed.empty()) {
                memcpy(obj.packed_trx.data(), packed.data(), packed.size());
            }
            obj.trx_id = v["trx_id"].as<transaction_id_type>();
            obj.expiration = v["expiration"].as<fc::time_point_sec>();
        });
        ++count;
    }
    return count;
}

inline uint32_t import_block_post_validations(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<validator_confirmation_index>();
        mutable_idx.set_next_id(validator_confirmation_object_id_type(id_val));

        db.create<validator_confirmation_object>([&](validator_confirmation_object& obj) {
            // backward compat: old snapshots used current_shuffled_witnesses[_validations]
            if (v.get_object().contains("current_shuffled_witnesses") &&
                !v.get_object().contains("current_shuffled_validators")) {
                fc::mutable_variant_object mv(v.get_object());
                mv.set("current_shuffled_validators", v["current_shuffled_witnesses"]);
                mv.set("current_shuffled_validators_validations", v["current_shuffled_witnesses_validations"]);
                fc::from_variant(fc::variant(mv), obj);
            } else {
                fc::from_variant(v, obj);
            }
        });
        ++count;
    }
    return count;
}

// Simple objects (no shared_string) - use generic import with fc::from_variant
template<typename ObjectType, typename IndexType>
uint32_t import_simple_objects(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<IndexType>();
        mutable_idx.set_next_id(typename ObjectType::id_type(id_val));

        db.create<ObjectType>([&](ObjectType& obj) {
            fc::from_variant(v, obj);
        });
        ++count;
    }
    return count;
}

/// Import validator_penalty_expire objects with backward compat for old
/// "witness" field name inside the object (pre-rename snapshots).
inline uint32_t import_validator_penalty_expire(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<validator_penalty_expire_index>();
        mutable_idx.set_next_id(validator_penalty_expire_object::id_type(id_val));

        db.create<validator_penalty_expire_object>([&](validator_penalty_expire_object& obj) {
            // backward compat: old snapshots used "witness" field name
            if (v.get_object().contains("validator")) {
                obj.validator = v["validator"].as<account_name_type>();
            } else if (v.get_object().contains("witness")) {
                obj.validator = v["witness"].as<account_name_type>();
            }
            obj.penalty_percent = static_cast<int16_t>(v["penalty_percent"].as_int64());
            obj.expires = v["expires"].as<fc::time_point_sec>();
        });
        ++count;
    }
    return count;
}

// Objects with shared_string: committee_request, invite, paid_subscription, proposal
inline uint32_t import_committee_requests(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<committee_request_index>();
        mutable_idx.set_next_id(committee_request_object_id_type(id_val));

        db.create<committee_request_object>([&](committee_request_object& obj) {
            obj.request_id = v["request_id"].as_uint64();
            detail::set_shared_string(obj.url, v["url"]);
            obj.creator = v["creator"].as<account_name_type>();
            obj.worker = v["worker"].as<account_name_type>();
            obj.required_amount_min = v["required_amount_min"].as<asset>();
            obj.required_amount_max = v["required_amount_max"].as<asset>();
            obj.start_time = v["start_time"].as<fc::time_point_sec>();
            obj.duration = v["duration"].as_uint64();
            obj.end_time = v["end_time"].as<fc::time_point_sec>();
            obj.status = static_cast<uint16_t>(v["status"].as_uint64());
            obj.votes_count = v["votes_count"].as_uint64();
            obj.conclusion_time = v["conclusion_time"].as<fc::time_point_sec>();
            obj.conclusion_payout_amount = v["conclusion_payout_amount"].as<asset>();
            obj.payout_amount = v["payout_amount"].as<asset>();
            obj.remain_payout_amount = v["remain_payout_amount"].as<asset>();
            obj.last_payout_time = v["last_payout_time"].as<fc::time_point_sec>();
            obj.payout_time = v["payout_time"].as<fc::time_point_sec>();
        });
        ++count;
    }
    return count;
}

inline uint32_t import_invites(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<invite_index>();
        mutable_idx.set_next_id(invite_object_id_type(id_val));

        db.create<invite_object>([&](invite_object& obj) {
            obj.creator = v["creator"].as<account_name_type>();
            obj.receiver = v["receiver"].as<account_name_type>();
            obj.invite_key = v["invite_key"].as<graphene::protocol::public_key_type>();
            detail::set_shared_string(obj.invite_secret, v["invite_secret"]);
            obj.balance = v["balance"].as<asset>();
            obj.claimed_balance = v["claimed_balance"].as<asset>();
            obj.create_time = v["create_time"].as<fc::time_point_sec>();
            obj.claim_time = v["claim_time"].as<fc::time_point_sec>();
            obj.status = static_cast<uint16_t>(v["status"].as_uint64());
        });
        ++count;
    }
    return count;
}

inline uint32_t import_paid_subscriptions(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<paid_subscription_index>();
        mutable_idx.set_next_id(paid_subscription_object_id_type(id_val));

        db.create<paid_subscription_object>([&](paid_subscription_object& obj) {
            obj.creator = v["creator"].as<account_name_type>();
            detail::set_shared_string(obj.url, v["url"]);
            obj.levels = static_cast<uint16_t>(v["levels"].as_uint64());
            obj.amount = v["amount"].as<share_type>();
            obj.period = static_cast<uint16_t>(v["period"].as_uint64());
            obj.update_time = v["update_time"].as<fc::time_point_sec>();
        });
        ++count;
    }
    return count;
}

inline uint32_t import_proposals(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<proposal_index>();
        mutable_idx.set_next_id(proposal_object_id_type(id_val));

        db.create<proposal_object>([&](proposal_object& obj) {
            obj.author = v["author"].as<account_name_type>();
            detail::set_shared_string(obj.title, v["title"]);
            detail::set_shared_string(obj.memo, v["memo"]);
            obj.expiration_time = v["expiration_time"].as<fc::time_point_sec>();
            if (v.get_object().contains("review_period_time") && !v["review_period_time"].is_null()) {
                obj.review_period_time = v["review_period_time"].as<fc::time_point_sec>();
            }
            // proposed_operations is buffer_type
            auto ops_data = v["proposed_operations"].as<std::vector<char>>();
            obj.proposed_operations.resize(ops_data.size());
            if (!ops_data.empty()) {
                memcpy(obj.proposed_operations.data(), ops_data.data(), ops_data.size());
            }
            // Approval sets
            auto ra = v["required_active_approvals"].as<fc::flat_set<account_name_type>>();
            for (const auto& a : ra) obj.required_active_approvals.insert(a);
            auto aa = v["available_active_approvals"].as<fc::flat_set<account_name_type>>();
            for (const auto& a : aa) obj.available_active_approvals.insert(a);
            auto rm = v["required_master_approvals"].as<fc::flat_set<account_name_type>>();
            for (const auto& a : rm) obj.required_master_approvals.insert(a);
            auto am = v["available_master_approvals"].as<fc::flat_set<account_name_type>>();
            for (const auto& a : am) obj.available_master_approvals.insert(a);
            auto rr = v["required_regular_approvals"].as<fc::flat_set<account_name_type>>();
            for (const auto& a : rr) obj.required_regular_approvals.insert(a);
            auto ar = v["available_regular_approvals"].as<fc::flat_set<account_name_type>>();
            for (const auto& a : ar) obj.available_regular_approvals.insert(a);
            auto ak = v["available_key_approvals"].as<fc::flat_set<graphene::protocol::public_key_type>>();
            for (const auto& k : ak) obj.available_key_approvals.insert(k);
        });
        ++count;
    }
    return count;
}

inline uint32_t import_account_metadata(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<account_metadata_index>();
        mutable_idx.set_next_id(account_metadata_id_type(id_val));

        db.create<account_metadata_object>([&](account_metadata_object& obj) {
            obj.account = v["account"].as<account_name_type>();
            detail::set_shared_string(obj.json_metadata, v["json_metadata"]);
        });
        ++count;
    }
    return count;
}

inline uint32_t import_master_authority_history(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<master_authority_history_index>();
        mutable_idx.set_next_id(master_authority_history_id_type(id_val));

        db.create<master_authority_history_object>([&](master_authority_history_object& obj) {
            obj.account = v["account"].as<account_name_type>();
            detail::set_shared_authority(obj.previous_master_authority, v["previous_master_authority"]);
            obj.last_valid_time = v["last_valid_time"].as<fc::time_point_sec>();
        });
        ++count;
    }
    return count;
}

inline uint32_t import_account_recovery_requests(
    graphene::chain::database& db,
    const fc::variants& arr
) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<account_recovery_request_index>();
        mutable_idx.set_next_id(account_recovery_request_id_type(id_val));

        db.create<account_recovery_request_object>([&](account_recovery_request_object& obj) {
            obj.account_to_recover = v["account_to_recover"].as<account_name_type>();
            detail::set_shared_authority(obj.new_master_authority, v["new_master_authority"]);
            obj.expires = v["expires"].as<fc::time_point_sec>();
        });
        ++count;
    }
    return count;
}

// ────────────────────────────────────────────────────────────────────────────
// HF14 PM import helpers (shared_string members need set_shared_string)
// ────────────────────────────────────────────────────────────────────────────

inline uint32_t import_pm_oracles(graphene::chain::database& db, const fc::variants& arr) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<pm_oracle_index>();
        mutable_idx.set_next_id(pm_oracle_id_type(id_val));
        db.create<pm_oracle_object>([&](pm_oracle_object& obj) {
            obj.owner              = v["owner"].as<account_name_type>();
            obj.insurance          = v["insurance"].as<share_type>();
            obj.fee_percent        = static_cast<uint16_t>(v["fee_percent"].as_uint64());
            obj.fixed_fee          = v["fixed_fee"].as<share_type>();
            set_shared_string(obj.rules_url, v["rules_url"]);
            obj.active_since       = v["active_since"].as<fc::time_point_sec>();
            obj.last_active_time   = v["last_active_time"].as<fc::time_point_sec>();
            obj.banned_until       = v["banned_until"].as<fc::time_point_sec>();
            obj.markets_accepted   = static_cast<uint32_t>(v["markets_accepted"].as_uint64());
            obj.markets_resolved   = static_cast<uint32_t>(v["markets_resolved"].as_uint64());
            obj.no_contest_count   = static_cast<uint32_t>(v["no_contest_count"].as_uint64());
            obj.missed_count       = static_cast<uint32_t>(v["missed_count"].as_uint64());
            obj.disputes_received  = static_cast<uint32_t>(v["disputes_received"].as_uint64());
            obj.disputes_lost      = static_cast<uint32_t>(v["disputes_lost"].as_uint64());
            obj.disputes_won       = static_cast<uint32_t>(v["disputes_won"].as_uint64());
            obj.disputes_auto_closed = static_cast<uint32_t>(v["disputes_auto_closed"].as_uint64());
            obj.dispute_responses_missed = static_cast<uint32_t>(v["dispute_responses_missed"].as_uint64());
            obj.total_volume_resolved = v["total_volume_resolved"].as<share_type>();
            obj.total_insurance_slashed = v["total_insurance_slashed"].as<share_type>();
            obj.avg_resolution_time = static_cast<uint32_t>(v["avg_resolution_time"].as_uint64());
            obj.penalty_stamps     = static_cast<uint32_t>(v["penalty_stamps"].as_uint64());
            obj.bans_received      = static_cast<uint32_t>(v["bans_received"].as_uint64());
            if (v.get_object().contains("last_penalty_stamp_time"))
                obj.last_penalty_stamp_time = v["last_penalty_stamp_time"].as<fc::time_point_sec>();
            // Resolver that set the current ban (may pm_unban). Present since HF14, but the
            // importer never copied it: after a restore the ban could no longer be lifted,
            // because pm_unban matches banned_by. contains() keeps the older test snapshots
            // (and hand-trimmed ones) working, like the neighbours below.
            if (v.get_object().contains("banned_by"))
                obj.banned_by = v["banned_by"].as<account_name_type>();
            if (v.get_object().contains("auto_accept_creator"))
                obj.auto_accept_creator  = v["auto_accept_creator"].as<account_name_type>();
            if (v.get_object().contains("auto_accept_resolver"))
                obj.auto_accept_resolver = v["auto_accept_resolver"].as<account_name_type>();
            if (v.get_object().contains("auto_accept"))
                obj.auto_accept          = v["auto_accept"].as<bool>();
            // Oracle-metrics fields (P1-P5, display-only): forward-compatible import so a snapshot
            // taken after the upgrade keeps the gauges/histogram; old snapshots (fields absent)
            // stay zeroed and pm_seed_oracle_gauges() re-derives the gauges on the next block.
            if (v.get_object().contains("markets_in_dispute_window"))
                obj.markets_in_dispute_window  = static_cast<uint32_t>(v["markets_in_dispute_window"].as_uint64());
            // Live-market gauge, seeded once per oracle from dgpo.pm_active_markets_seeded.
            // Present since HF14, but the importer never copied it; the one-time seed does not
            // re-run, so a restore left the gauge at 0 for good.
            if (v.get_object().contains("active_markets"))
                obj.active_markets = static_cast<uint32_t>(v["active_markets"].as_uint64());
            if (v.get_object().contains("disputes_awaiting_response"))
                obj.disputes_awaiting_response = static_cast<uint32_t>(v["disputes_awaiting_response"].as_uint64());
            if (v.get_object().contains("disputes_awaiting_decision"))
                obj.disputes_awaiting_decision = static_cast<uint32_t>(v["disputes_awaiting_decision"].as_uint64());
            if (v.get_object().contains("resolved_late_count"))
                obj.resolved_late_count  = static_cast<uint32_t>(v["resolved_late_count"].as_uint64());
            if (v.get_object().contains("resolution_time_hist"))
                obj.resolution_time_hist = v["resolution_time_hist"].as<fc::array<share_type, 8>>();
            // HF16: forward-accumulating no-contest attribution counter; absent in pre-HF16
            // snapshots, where 0 is the correct starting point (no backfill — see pm_objects.hpp).
            if (v.get_object().contains("no_contest_slashed_total"))
                obj.no_contest_slashed_total = v["no_contest_slashed_total"].as<share_type>();
        });
        ++count;
    }
    return count;
}

inline uint32_t import_pm_markets(graphene::chain::database& db, const fc::variants& arr) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<pm_market_index>();
        mutable_idx.set_next_id(pm_market_id_type(id_val));
        db.create<pm_market_object>([&](pm_market_object& obj) {
            obj.creator            = v["creator"].as<account_name_type>();
            obj.oracle             = v["oracle"].as<account_name_type>();
            obj.market_type        = static_cast<uint8_t>(v["market_type"].as_uint64());
            obj.outcome_count      = static_cast<uint8_t>(v["outcome_count"].as_uint64());
            set_shared_string(obj.url, v["url"]);
            obj.status             = static_cast<int8_t>(v["status"].as_int64());
            obj.payout_status      = static_cast<uint8_t>(v["payout_status"].as_uint64());
            obj.created_time       = v["created_time"].as<fc::time_point_sec>();
            obj.betting_expiration = v["betting_expiration"].as<fc::time_point_sec>();
            obj.result_expiration  = v["result_expiration"].as<fc::time_point_sec>();
            if (v.get_object().contains("finalized_time"))
                obj.finalized_time = v["finalized_time"].as<fc::time_point_sec>();
            // H1: without this, pending markets (status 0) import with accept_deadline=epoch and the
            // pending-acceptance cron voids them on the very next block — consensus divergence between
            // a snapshot-imported node and a replaying node. contains-guarded for pre-field snapshots.
            if (v.get_object().contains("accept_deadline"))
                obj.accept_deadline = v["accept_deadline"].as<fc::time_point_sec>();
            if (v.get_object().contains("decision_url"))
                set_shared_string(obj.decision_url, v["decision_url"]);
            if (v.get_object().contains("decision_reason"))
                set_shared_string(obj.decision_reason, v["decision_reason"]);
            obj.resolved_outcome   = static_cast<int16_t>(v["resolved_outcome"].as_int64());
            obj.reserve_a          = v["reserve_a"].as<share_type>();
            obj.reserve_b          = v["reserve_b"].as<share_type>();
            obj.k                  = v["k"].as<fc::uint128_t>();
            obj.a_bets_sum         = v["a_bets_sum"].as<share_type>();
            obj.b_bets_sum         = v["b_bets_sum"].as<share_type>();
            obj.lmsr_b             = v["lmsr_b"].as<share_type>();
            obj.lmsr_subsidy       = v["lmsr_subsidy"].as<share_type>();
            obj.bets_sum           = v["bets_sum"].as<share_type>();
            obj.liquidity_sum      = v["liquidity_sum"].as<share_type>();
            obj.oracle_fee_percent    = static_cast<uint16_t>(v["oracle_fee_percent"].as_uint64());
            obj.creator_fee_percent   = static_cast<uint16_t>(v["creator_fee_percent"].as_uint64());
            obj.liquidity_fee_percent = static_cast<uint16_t>(v["liquidity_fee_percent"].as_uint64());
            obj.oracle_fixed_fee   = v["oracle_fixed_fee"].as<share_type>();
            obj.liquidity_fee_earned = v["liquidity_fee_earned"].as<share_type>();
            obj.forfeit_pool       = v["forfeit_pool"].as<share_type>();
            obj.time_penalty_type  = static_cast<uint8_t>(v["time_penalty_type"].as_uint64());
            obj.time_penalty_value = static_cast<uint32_t>(v["time_penalty_value"].as_uint64());
            obj.penalty_curve_type = static_cast<uint8_t>(v["penalty_curve_type"].as_uint64());
            obj.allow_early_resolution = v["allow_early_resolution"].as_bool();
            obj.allow_cancellation = v["allow_cancellation"].as_bool();
            obj.allow_batch        = v["allow_batch"].as_bool();
            obj.allow_instant_bet  = v["allow_instant_bet"].as_bool();
            obj.endogeneity_tier   = static_cast<uint8_t>(v["endogeneity_tier"].as_uint64());
            obj.current_epoch      = static_cast<uint32_t>(v["current_epoch"].as_uint64());
            obj.dispute_mode       = static_cast<uint8_t>(v["dispute_mode"].as_uint64());
            obj.dispute_resolver   = v["dispute_resolver"].as<account_name_type>();
            if (v.get_object().contains("dispute_penalty_percent"))
                obj.dispute_penalty_percent = static_cast<int16_t>(v["dispute_penalty_percent"].as_int64());
            // #349: restore the per-market deferred-claim counter (contains-guarded — older snapshots
            // predate it and correctly default to 0). Without this the cap would reset on reimport.
            if (v.get_object().contains("deferred_claim_count"))
                obj.deferred_claim_count = static_cast<uint32_t>(v["deferred_claim_count"].as_uint64());
            // M4: live unrevealed-commit backlog counter (contains-guarded — pre-M4 snapshots
            // default to 0; reveal/forfeit decrements are clamped, so drift can only relax the cap).
            if (v.get_object().contains("open_commits"))
                obj.open_commits = static_cast<uint32_t>(v["open_commits"].as_uint64());
            // HF16: per-market frozen no-contest price. Both fields move together; a snapshot from
            // before the fork has neither, and the defaults (0/false) are exactly the "legacy row"
            // state the settlement expects.
            if (v.get_object().contains("no_contest_fee"))
                obj.no_contest_fee = v["no_contest_fee"].as<share_type>();
            if (v.get_object().contains("no_contest_fee_frozen"))
                obj.no_contest_fee_frozen = v["no_contest_fee_frozen"].as<bool>();
            // NB: `metadata` is no longer a consensus field (moved off-chain to the
            // prediction_market_api plugin); older snapshots that still carry it are ignored.
        });
        ++count;
    }
    return count;
}

// NON-consensus PM metadata (10 shared_string fields → needs a dedicated handler, not the generic
// fc::from_variant path). Only called when the section is present AND the index is registered.
inline uint32_t import_pm_market_meta(graphene::chain::database& db, const fc::variants& arr) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<pm_market_meta_index>();
        mutable_idx.set_next_id(pm_market_meta_id_type(id_val));
        db.create<pm_market_meta_object>([&](pm_market_meta_object& obj) {
            obj.market = v["market"].as<pm_market_id_type>();
            set_shared_string(obj.category,             v["category"]);
            set_shared_string(obj.subcategory,          v["subcategory"]);
            set_shared_string(obj.tags,                 v["tags"]);
            set_shared_string(obj.banned_jurisdictions, v["banned_jurisdictions"]);
            set_shared_string(obj.title,                v["title"]);
            set_shared_string(obj.image,                v["image"]);
            set_shared_string(obj.condition_id,         v["condition_id"]);
            set_shared_string(obj.description,          v["description"]);
            set_shared_string(obj.event,                v["event"]);
            set_shared_string(obj.event_title,          v["event_title"]);
            if (v.get_object().contains("child"))
                obj.child = v["child"].as_bool();
            obj.expiry = v["expiry"].as<fc::time_point_sec>();
        });
        ++count;
    }
    return count;
}

inline uint32_t import_pm_outcomes(graphene::chain::database& db, const fc::variants& arr) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<pm_outcome_index>();
        mutable_idx.set_next_id(pm_outcome_id_type(id_val));
        db.create<pm_outcome_object>([&](pm_outcome_object& obj) {
            obj.market        = v["market"].as<pm_market_id_type>();
            obj.outcome_index = static_cast<uint8_t>(v["outcome_index"].as_uint64());
            set_shared_string(obj.label, v["label"]);
            obj.q             = v["q"].as<share_type>();
            obj.bets_sum      = v["bets_sum"].as<share_type>();
            obj.weight_sum    = v["weight_sum"].as<share_type>();
            obj.bets_count    = static_cast<uint32_t>(v["bets_count"].as_uint64());
        });
        ++count;
    }
    return count;
}

inline uint32_t import_agent_permissions(graphene::chain::database& db, const fc::variants& arr) {
    // HF15 agent access. Not import_simple_objects: `operations` is a shared_string, which needs the
    // allocator-aware setter rather than from_variant.
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto& mutable_idx = db.get_mutable_index<agent_permission_index>();
        mutable_idx.set_next_id(agent_permission_id_type(v["id"].as_int64()));
        db.create<agent_permission_object>([&](agent_permission_object& obj) {
            obj.account    = v["account"].as<account_name_type>();
            obj.agent_name = v["agent_name"].as<account_name_type>();
            obj.agent_key  = v["agent_key"].as<public_key_type>();
            set_shared_string(obj.operations, v["operations"]);
            obj.expiration = v["expiration"].as<fc::time_point_sec>();
            if (v.get_object().contains("addons"))
                set_shared_string(obj.addons, v["addons"]);
        });
        ++count;
    }
    return count;
}

inline uint32_t import_pm_disputes(graphene::chain::database& db, const fc::variants& arr) {
    uint32_t count = 0;
    for (const auto& v : arr) {
        auto id_val = v["id"].as_int64();
        auto& mutable_idx = db.get_mutable_index<pm_dispute_index>();
        mutable_idx.set_next_id(pm_dispute_id_type(id_val));
        db.create<pm_dispute_object>([&](pm_dispute_object& obj) {
            obj.market                   = v["market"].as<pm_market_id_type>();
            obj.disputer                 = v["disputer"].as<account_name_type>();
            obj.dispute_fee              = v["dispute_fee"].as<share_type>();
            set_shared_string(obj.reason, v["reason"]);
            obj.filed_time               = v["filed_time"].as<fc::time_point_sec>();
            obj.oracle_response_deadline = v["oracle_response_deadline"].as<fc::time_point_sec>();
            obj.dispute_mode             = static_cast<uint8_t>(v["dispute_mode"].as_uint64());
            obj.voting_end_time          = v["voting_end_time"].as<fc::time_point_sec>();
            obj.auto_close_time          = v["auto_close_time"].as<fc::time_point_sec>();
            obj.proposed_outcome         = static_cast<int16_t>(v["proposed_outcome"].as_int64());
            obj.status                   = static_cast<uint8_t>(v["status"].as_uint64());
            // M5 (audit 2026-08-13): the oracle's rebuttal pair was dropped on import, so an
            // imported dispute that had already been answered regressed to the awaiting_response
            // stage — gauge seeding and pm_oracle_dispute_left_open then decremented the wrong
            // bucket on close (permanent display drift). Contains-guarded: snapshots exported
            // before this fix carry no such keys.
            if (v.get_object().contains("oracle_response"))
                set_shared_string(obj.oracle_response, v["oracle_response"]);
            if (v.get_object().contains("oracle_response_time"))
                obj.oracle_response_time = v["oracle_response_time"].as<fc::time_point_sec>();
            // Ballot counter (replaces the O(n) recount in pm_dispute_vote). Contains-guarded like
            // the pair above; snapshots exported before it carry no key and are repaired by the
            // reconcile pass below, which runs once the ballots themselves are in.
            if (v.get_object().contains("ballots"))
                obj.ballots = static_cast<uint32_t>(v["ballots"].as_uint64());
        });
        ++count;
    }
    return count;
}

/// Make every dispute's ballot counter agree with the ballots actually present. Disputes are
/// imported BEFORE their votes, so this cannot be folded into the loop above; it also repairs
/// pre-field snapshots (counter absent → 0) and catches drift in ones that do carry the key.
/// One pass over the vote index, which the import already paid for once.
/// The one state where counter and rows legitimately differ is a snapshot taken mid-GC (ballots are
/// dropped before the dispute row, both under the block budget): rebuilding to the smaller number is
/// harmless, since the only reader is the ballot cap and that market can no longer take votes.
inline uint32_t reconcile_pm_dispute_ballots(graphene::chain::database& db) {
    const auto& vidx = db.get_index<pm_dispute_vote_index>().indices().get<by_market_voter>();
    const auto& didx = db.get_index<pm_dispute_index>().indices().get<by_market>();
    std::map<pm_market_id_type, uint32_t> seen;
    for (const auto& v : vidx) ++seen[v.market];
    uint32_t repaired = 0;
    for (const auto& d : didx) {
        auto it = seen.find(d.market);
        const uint32_t actual = (it == seen.end()) ? 0u : it->second;
        if (d.ballots != actual) {
            db.modify(d, [&](pm_dispute_object& obj) { obj.ballots = actual; });
            ++repaired;
        }
    }
    return repaired;
}

} // namespace detail

// ============================================================================
// Plugin implementation
// ============================================================================

class snapshot_plugin::plugin_impl {
public:
    plugin_impl() : db(appbase::app().get_plugin<chain::plugin>().db()) {}
    ~plugin_impl() {
        stop_server();
    }

    graphene::chain::database& db;

    std::string snapshot_path;        // --snapshot: load from this path
    bool snapshot_auto_latest = false; // --snapshot-auto-latest: auto-find latest snapshot in snapshot-dir
    bool allow_snapshot_rewind = false; // --allow-snapshot-rewind: import a snapshot older than head/LIB (dangerous)
    std::string create_snapshot_path; // --create-snapshot: create at this path
    uint32_t snapshot_at_block = 0;   // --snapshot-at-block: create when block N is reached
    uint32_t snapshot_every_n_blocks = 0; // --snapshot-every-n-blocks: periodic snapshot
    std::string snapshot_dir;         // --snapshot-dir: directory for auto-generated snapshots
    uint32_t snapshot_max_age_days = 90; // --snapshot-max-age-days: delete snapshots older than N days (0 = disabled)

    // Deferred snapshot creation (to avoid interrupting validator block production)
    bool snapshot_pending = false;        // deferred snapshot flag
    std::string pending_snapshot_path;    // path for deferred snapshot
    fc::time_point_sec pending_snapshot_safe_after_time; // earliest head_block_time safe to start deferred snapshot
    std::atomic<bool> snapshot_in_progress{false}; // async snapshot creation guard

    // Stale snapshot detection: set at startup when the latest snapshot is
    // older than the DLT block log's start block. A fresh snapshot is created
    // on the first synced block to prevent serving a broken snapshot.
    bool needs_fresh_snapshot = false;

    // Snapshot P2P sync config
    // --snapshot-include-pm-meta: serialize the (non-consensus) PM metadata index into the
    // snapshot so titles/images/tags survive DLT block-log rotation and snapshot hand-off. Default
    // ON. When OFF (or when importing an older snapshot that lacks the section) the node falls back
    // to rebuilding meta from pm_create_market ops (live seed + DLT backfill).
    bool include_pm_meta = true;
    // --snapshot-pm-legacy-residual: the PM token-supply invariant is satoshi-exact on a fresh
    // chain (delta == 0), so the default is 0 = strict. A testnet that carries frozen PRE-FIX
    // leverage-exit dust in its snapshot can set this to that known constant (e.g. -9079) to
    // tolerate exactly that legacy value while still catching any NEW divergence. MUST stay 0 on
    // mainnet / after a clean state rebuild. (B1: PR #124 review — was a hardcoded -9079 that
    // made every healthy/fresh chain fail import.)
    int64_t pm_supply_legacy_residual = 0;
    bool allow_snapshot_serving = false;
    bool allow_snapshot_serving_only_trusted = false;
    bool disable_snapshot_anti_spam = false;  // Skip all anti-spam checks (for trusted networks)
    std::string snapshot_serve_endpoint_str = "0.0.0.0:8092";
    std::vector<std::string> trusted_snapshot_peers;
    bool sync_snapshot_from_trusted_peer = false;

    // Diagnostic: test all trusted peers and exit
    bool test_trusted_seeds = false;

    // Parsed trusted IPs for server-side trust enforcement
    std::set<uint32_t> trusted_ips;  // numeric IP addresses (from snapshot-serve-allow-ip)

    // TCP server
    std::unique_ptr<fc::tcp_server> tcp_srv;
    fc::future<void> accept_loop_future;
    bool server_running = false;

    // Dedicated thread for snapshot server fibers.
    // fc::async() schedules fibers on fc::thread::current(), but the main thread
    // never runs the fc fiber scheduler (it's blocked in io_serv->run()).
    // Without a dedicated thread, accept_loop and handle_connection fibers
    // are queued but never executed — connections hang forever.
    // This mirrors the P2P plugin's approach (p2p_thread).
    std::unique_ptr<fc::thread> server_thread;

    // Dedicated thread for async snapshot creation.
    // fc::async() on the main thread won't execute because io_serv->run()
    // never pumps the fc fiber scheduler.  This thread runs snapshot I/O
    // (which can take 3+ seconds) outside the write-lock scope so the main
    // thread is not blocked and API/P2P reads don't time out.
    std::unique_ptr<fc::thread> snapshot_thread;
    fc::future<void> snapshot_future;

    // Accept loop watchdog: detects and restarts dead accept loops
    fc::future<void> watchdog_future;
    std::atomic<bool> watchdog_running{false};
    static constexpr uint32_t WATCHDOG_CHECK_INTERVAL_SEC = 30;
    std::atomic<fc::time_point> last_accept_activity{fc::time_point::now()};

    // Anti-spam: active sessions per IP (max MAX_SESSIONS_PER_IP concurrent sessions per IP)
    static constexpr uint32_t MAX_SESSIONS_PER_IP = 3;
    std::map<uint32_t, uint32_t> active_sessions;  // IP -> concurrent session count

    // Anti-spam: rate limiting (max N connections per hour per IP)
    static constexpr uint32_t MAX_CONNECTIONS_PER_HOUR = 10;
    static constexpr uint64_t RATE_LIMIT_WINDOW_SEC = 3600; // 1 hour
    std::map<uint32_t, std::vector<fc::time_point>> connection_history; // IP -> timestamps

    // Mutex protecting active_sessions and connection_history.
    // Required because handle_connection runs in separate fc::async fibers
    // while accept_loop also accesses these structures.
    fc::mutex sessions_mutex;

    // Cached snapshot info for serving (avoids re-reading file on each request)
    std::string cached_snap_path;
    uint64_t cached_snap_size = 0;
    fc::sha256 cached_snap_checksum;
    uint32_t cached_snap_block_num = 0;

    // Async connection tracking
    static constexpr uint32_t MAX_CONCURRENT_CONNECTIONS = 5;
    static constexpr uint32_t CONNECTION_TIMEOUT_SEC = 60;
    std::atomic<uint32_t> active_connection_count{0};

    // Max snapshot file size for download (2 GB)
    static constexpr uint64_t MAX_SNAPSHOT_SIZE = 2ULL * 1024 * 1024 * 1024;

    boost::signals2::scoped_connection applied_block_conn;
    boost::signals2::scoped_connection dlt_reset_conn;

    // Stalled sync detection for DLT mode
    bool enable_stalled_sync_detection = false;
    uint32_t stalled_sync_timeout_minutes = 5;

    // Write-lock deadlock detector threshold.  If a single writer holds the
    // database write lock continuously for longer than this — and no expected
    // long write (snapshot import, reindex/replay) is in progress — the node
    // is wedged and we hard-exit for a runit restart.  Well above any healthy
    // push_block / fork-switch (sub-second to a few seconds), well below the
    // minutes a wedge would otherwise spin.
    static constexpr uint64_t WRITE_LOCK_DEADLOCK_MS = 45000;

    // Flap window for the deadlock detector.  Each detection ends in _Exit, so
    // we persist exit timestamps to a marker file and count how many happened
    // within this window — a high count means the restart isn't fixing the
    // wedge (a deterministic re-trigger), which is the signal to dig deeper.
    static constexpr uint32_t WRITE_LOCK_DEADLOCK_FLAP_WINDOW_SEC = 1800; // 30 min
    fc::time_point last_block_received_time;
    std::unique_ptr<fc::thread> stalled_sync_thread;  // dedicated thread (main thread can't run fc fibers)
    fc::future<void> stalled_sync_check_future;
    std::atomic<bool> stalled_sync_check_running{false};
    bool _p2p_recovery_attempted = false;  // guard: try P2P recovery before snapshot download
    uint32_t _last_stalled_check_head = 0;  // track head for emergency follower detection
    std::atomic<bool> _snapshot_reloading{false};  // guard: block on_applied_block during snapshot reload
    std::atomic<bool> _restore_in_progress{false}; // operator-requested restore (admin API)
    // Set by request_forced_recovery() (validator's DLT minority-fork escalation), consumed by
    // the stalled-sync check thread the moment it looks at the timer: the request must not wait
    // for the timeout, because a state re-deriving the same fork never "arrives".
    std::atomic<bool> forced_recovery_requested{false};
    fc::time_point sync_ended_at;  // when is_syncing last transitioned to false
    std::atomic<bool> cancel_snapshot_requested{false};  // cancellation flag for in-progress snapshot

    void create_snapshot(const fc::path& output_path, std::function<void()> after_db_read = nullptr);
    void load_snapshot(const fc::path& input_path);

    void on_applied_block(const graphene::protocol::signed_block& b);
    void start_stalled_sync_detection();
    void stop_stalled_sync_detection();
    void check_stalled_sync_loop();

    // --- Snapshot P2P sync ---
    void start_server();
    void stop_server();
    void accept_loop();
    void handle_connection(fc::tcp_socket& sock, fc::time_point deadline, uint32_t remote_ip);
    void update_snapshot_cache(const fc::path& snap_path);

    fc::path find_latest_snapshot();
    std::string download_snapshot_from_peers();
    void test_all_trusted_peers();
    void cleanup_old_snapshots();

private:
    // Core snapshot serialization (caller must hold appropriate lock)
    void write_snapshot_to_file(const fc::path& output_path, snapshot_header header, fc::mutable_variant_object state);

    // Export: convert all objects to variants and write to file
    fc::variant export_index_to_variant(const std::string& type_name);

    // Serialize all object sections to JSON
    fc::mutable_variant_object serialize_state();
};

// Out-of-class definitions for static constexpr members (required for ODR-use in C++14)
constexpr uint32_t snapshot_plugin::plugin_impl::MAX_SESSIONS_PER_IP;
constexpr uint64_t snapshot_plugin::plugin_impl::MAX_SNAPSHOT_SIZE;
constexpr uint32_t snapshot_plugin::plugin_impl::MAX_CONNECTIONS_PER_HOUR;
constexpr uint64_t snapshot_plugin::plugin_impl::RATE_LIMIT_WINDOW_SEC;
constexpr uint32_t snapshot_plugin::plugin_impl::MAX_CONCURRENT_CONNECTIONS;
constexpr uint32_t snapshot_plugin::plugin_impl::CONNECTION_TIMEOUT_SEC;
constexpr uint32_t snapshot_plugin::plugin_impl::WATCHDOG_CHECK_INTERVAL_SEC;
constexpr uint64_t snapshot_plugin::plugin_impl::WRITE_LOCK_DEADLOCK_MS;
constexpr uint32_t snapshot_plugin::plugin_impl::WRITE_LOCK_DEADLOCK_FLAP_WINDOW_SEC;

fc::mutable_variant_object snapshot_plugin::plugin_impl::serialize_state() {
    fc::mutable_variant_object state;

    // Helper macro to export an index with per-section and per-object timing.
    // Logs elapsed time per section and warns if any single fc::to_variant call
    // takes more than 200ms (helps pinpoint occasional hang, see p63 incident).
    auto serialize_start = fc::time_point::now();
    fc::time_point last_progress = serialize_start;
    #define EXPORT_INDEX(index_type, obj_type, name) \
    { \
        if (cancel_snapshot_requested.load(std::memory_order_relaxed)) { \
            wlog("Snapshot cancelled during serialization (before ${type})", ("type", name)); \
            FC_THROW_EXCEPTION(fc::canceled_exception, "Snapshot cancelled during serialization (before ${type})", ("type", name)); \
        } \
        auto _section_start = fc::time_point::now(); \
        ilog(CLOG_GREEN "Snapshot: begin ${type}" CLOG_RESET, ("type", name)); \
        fc::variants arr; \
        const auto& idx = db.get_index<index_type>().indices(); \
        uint32_t _obj_n = 0; \
        for (auto itr = idx.begin(); itr != idx.end(); ++itr, ++_obj_n) { \
            auto _obj_start = fc::time_point::now(); \
            fc::variant v; \
            fc::to_variant(*itr, v); \
            arr.push_back(std::move(v)); \
            auto _obj_us = (fc::time_point::now() - _obj_start).count(); \
            if (_obj_us > 200000LL) { \
                wlog("Snapshot: slow to_variant #${n} in ${type}: ${ms}ms", \
                     ("n", _obj_n)("type", name)("ms", _obj_us / 1000)); \
            } \
        } \
        state[name] = std::move(arr); \
        auto _section_ms = (fc::time_point::now() - _section_start).count() / 1000; \
        ilog(CLOG_GREEN "Snapshot: exported ${n} ${type} in ${ms}ms" CLOG_RESET, \
             ("n", state[name].get_array().size())("type", name)("ms", _section_ms)); \
        last_progress = fc::time_point::now(); \
    }

    // CRITICAL objects
    EXPORT_INDEX(dynamic_global_property_index, dynamic_global_property_object, "dynamic_global_property")
    EXPORT_INDEX(validator_schedule_index, validator_schedule_object, "validator_schedule")
    EXPORT_INDEX(hardfork_property_index, hardfork_property_object, "hardfork_property")
    EXPORT_INDEX(account_index, account_object, "account")
    EXPORT_INDEX(account_authority_index, account_authority_object, "account_authority")
    EXPORT_INDEX(validator_index, validator_object, "validator")
    EXPORT_INDEX(validator_vote_index, validator_vote_object, "validator_vote")
    // Sanity: if validators exist but votes are absent, the chainbase type enum
    // likely shifted (types added/removed before validator_vote_object_type).
    // This would silently corrupt the snapshot.
    {
        auto n_validators = state["validator"].get_array().size();
        auto n_votes      = state["validator_vote"].get_array().size();
        if (n_validators > 0 && n_votes == 0)
            wlog("SNAPSHOT INTEGRITY: ${v} validators but 0 validator votes — "
                 "validator_vote_index may be empty due to chainbase type-enum mismatch. "
                 "Snapshot will be INCOMPLETE.",
                 ("v", n_validators));
    }
    EXPORT_INDEX(block_summary_index, block_summary_object, "block_summary")
    EXPORT_INDEX(content_index, content_object, "content")
    EXPORT_INDEX(content_vote_index, content_vote_object, "content_vote")
    EXPORT_INDEX(validator_confirmation_index, validator_confirmation_object, "block_post_validation")

    if (cancel_snapshot_requested.load(std::memory_order_relaxed)) {
        wlog("Snapshot cancelled during serialization (before transaction)");
        FC_THROW_EXCEPTION(fc::canceled_exception, "Snapshot cancelled during serialization (before transaction)");
    }

    // IMPORTANT objects
    // Export only confirmed (block-applied) transactions, excluding any
    // pending mempool transactions.  Snapshot creation runs asynchronously
    // on a background thread, AFTER without_pending_transactions has
    // re-applied pending transactions.  If we export them, the importing
    // node's transaction_index will contain unconfirmed transaction IDs.
    // When the next block arrives via P2P (applied without
    // skip_transaction_dupe_check), any transaction that was pending at
    // snapshot time and is included in that block will trigger
    // "Duplicate transaction check failed".
    //
    // The validator node needs this index to avoid producing blocks with
    // duplicate transactions, so we must export confirmed entries.
    {
        fc::flat_set<transaction_id_type> pending_ids;
        // Safety analysis for _pending_tx access:
        // This code runs inside with_strong_read_lock.
        // push_transaction uses with_weak_write_lock, which is
        // compatible with strong_read_lock — so a concurrent
        // API accept_transaction CAN modify _pending_tx while we
        // iterate.  However, during snapshot creation P2P is paused
        // (block_processing_paused=true), eliminating the main
        // source of concurrent writes.  The only remaining source
        // is RPC/API accept_transaction, which is rare during
        // snapshot creation.
        //
        // Copying IDs first minimizes the iteration window (deque
        // iteration is fast) but does not fully eliminate the race.
        // A full fix would require either:
        //   (a) pausing API transactions during snapshot, or
        //   (b) copying _pending_tx outside the read_lock scope
        //       (requires architectural change).
        // The practical risk is negligible given P2P pause.
        std::vector<transaction_id_type> pending_tx_ids;
        pending_tx_ids.reserve(db._pending_tx.size());
        for (const auto& ptx : db._pending_tx) {
            pending_tx_ids.push_back(ptx.id());
        }
        pending_ids.insert(pending_tx_ids.begin(), pending_tx_ids.end());

        fc::variants arr;
        const auto& idx = db.get_index<transaction_index>().indices();
        for (auto itr = idx.begin(); itr != idx.end(); ++itr) {
            if (pending_ids.find(itr->trx_id) != pending_ids.end()) {
                continue;  // skip pending mempool transaction
            }
            fc::variant v;
            fc::to_variant(*itr, v);
            arr.push_back(std::move(v));
        }
        state["transaction"] = std::move(arr);

        auto exported = state["transaction"].get_array().size();
        ilog(CLOG_GREEN "Exported ${n} transaction objects (skipped ${p} pending)" CLOG_RESET,
             ("n", exported)("p", pending_ids.size()));
    }
    EXPORT_INDEX(vesting_delegation_index, vesting_delegation_object, "vesting_delegation")
    EXPORT_INDEX(vesting_delegation_expiration_index, vesting_delegation_expiration_object, "vesting_delegation_expiration")
    EXPORT_INDEX(fix_vesting_delegation_index, fix_vesting_delegation_object, "fix_vesting_delegation")
    EXPORT_INDEX(withdraw_vesting_route_index, withdraw_vesting_route_object, "withdraw_vesting_route")
    EXPORT_INDEX(escrow_index, escrow_object, "escrow")
    if (cancel_snapshot_requested.load(std::memory_order_relaxed)) {
        wlog("Snapshot cancelled during serialization (before proposal)");
        FC_THROW_EXCEPTION(fc::canceled_exception, "Snapshot cancelled during serialization (before proposal)");
    }
    // proposal_object has bip::flat_set with shared allocators — custom export
    {
        fc::variants arr;
        const auto& idx = db.get_index<proposal_index>().indices();
        for (auto itr = idx.begin(); itr != idx.end(); ++itr) {
            fc::mutable_variant_object o;
            o["id"] = static_cast<int64_t>(itr->id._id);
            o["author"] = itr->author;
            o["title"] = std::string(itr->title.begin(), itr->title.end());
            o["memo"] = std::string(itr->memo.begin(), itr->memo.end());
            o["expiration_time"] = itr->expiration_time;
            if (itr->review_period_time.valid()) {
                o["review_period_time"] = *(itr->review_period_time);
            } else {
                o["review_period_time"] = fc::variant();
            }
            // buffer_type → vector<char>
            std::vector<char> ops_data(itr->proposed_operations.begin(), itr->proposed_operations.end());
            o["proposed_operations"] = ops_data;
            // bip::flat_set → fc::flat_set
            fc::flat_set<account_name_type> ra(itr->required_active_approvals.begin(), itr->required_active_approvals.end());
            o["required_active_approvals"] = ra;
            fc::flat_set<account_name_type> aa(itr->available_active_approvals.begin(), itr->available_active_approvals.end());
            o["available_active_approvals"] = aa;
            fc::flat_set<account_name_type> rm(itr->required_master_approvals.begin(), itr->required_master_approvals.end());
            o["required_master_approvals"] = rm;
            fc::flat_set<account_name_type> am(itr->available_master_approvals.begin(), itr->available_master_approvals.end());
            o["available_master_approvals"] = am;
            fc::flat_set<account_name_type> rr(itr->required_regular_approvals.begin(), itr->required_regular_approvals.end());
            o["required_regular_approvals"] = rr;
            fc::flat_set<account_name_type> ar(itr->available_regular_approvals.begin(), itr->available_regular_approvals.end());
            o["available_regular_approvals"] = ar;
            fc::flat_set<graphene::protocol::public_key_type> ak(itr->available_key_approvals.begin(), itr->available_key_approvals.end());
            o["available_key_approvals"] = ak;
            arr.push_back(fc::variant(o));
        }
        state["proposal"] = std::move(arr);
    }
    EXPORT_INDEX(required_approval_index, required_approval_object, "required_approval")
    EXPORT_INDEX(committee_request_index, committee_request_object, "committee_request")
    EXPORT_INDEX(committee_vote_index, committee_vote_object, "committee_vote")
    EXPORT_INDEX(invite_index, invite_object, "invite")
    EXPORT_INDEX(award_shares_expire_index, award_shares_expire_object, "award_shares_expire")
    EXPORT_INDEX(paid_subscription_index, paid_subscription_object, "paid_subscription")
    EXPORT_INDEX(paid_subscribe_index, paid_subscribe_object, "paid_subscribe")
    EXPORT_INDEX(validator_penalty_expire_index, validator_penalty_expire_object, "validator_penalty_expire")

    // OPTIONAL objects
    EXPORT_INDEX(content_type_index, content_type_object, "content_type")
    EXPORT_INDEX(account_metadata_index, account_metadata_object, "account_metadata")
    EXPORT_INDEX(master_authority_history_index, master_authority_history_object, "master_authority_history")
    EXPORT_INDEX(account_recovery_request_index, account_recovery_request_object, "account_recovery_request")
    EXPORT_INDEX(change_recovery_account_request_index, change_recovery_account_request_object, "change_recovery_account_request")

    // HF14 Prediction Market objects (empty before HF14 activates)
    EXPORT_INDEX(pm_oracle_index,         pm_oracle_object,         "pm_oracle")
    EXPORT_INDEX(pm_market_index,         pm_market_object,         "pm_market")
    EXPORT_INDEX(pm_outcome_index,        pm_outcome_object,        "pm_outcome")
    EXPORT_INDEX(pm_bet_index,            pm_bet_object,            "pm_bet")
    EXPORT_INDEX(pm_liquidity_index,      pm_liquidity_object,      "pm_liquidity")
    EXPORT_INDEX(pm_commit_index,         pm_commit_object,         "pm_commit")
    EXPORT_INDEX(pm_dispute_index,        pm_dispute_object,        "pm_dispute")
    EXPORT_INDEX(pm_dispute_vote_index,   pm_dispute_vote_object,   "pm_dispute_vote")
    EXPORT_INDEX(agent_permission_index,  agent_permission_object,  "agent_permission")
    EXPORT_INDEX(key_history_index,       key_history_object,       "key_history")
    EXPORT_INDEX(pm_lazy_pool_index,      pm_lazy_pool_object,      "pm_lazy_pool")
    EXPORT_INDEX(pm_lazy_deposit_index,   pm_lazy_deposit_object,   "pm_lazy_deposit")
    EXPORT_INDEX(pm_lazy_allocation_index,pm_lazy_allocation_object,"pm_lazy_allocation")
    EXPORT_INDEX(pm_leverage_position_index,pm_leverage_position_object,"pm_leverage_position")
    // B2 (PR #124): pending lazy-pool withdrawals. Was omitted → on reload the request objects
    // vanished while pm_lazy_pool.pending_withdrawals still carried their total, breaking the FIFO
    // payout queue (consensus divergence + funds stuck owed but unpayable). Serialize like its peers.
    EXPORT_INDEX(pm_lazy_withdraw_request_index,pm_lazy_withdraw_request_object,"pm_lazy_withdraw_request")
    // Early-exit deferred claims (F1/#300): outcome-contingent, forward-only (no seed) → MUST be
    // in the snapshot or they vanish on reload and the winners'/bucket accounting diverges.
    EXPORT_INDEX(pm_deferred_claim_index, pm_deferred_claim_object, "pm_deferred_claim")
    // In-flight settlement state (#432 D). A settlement now spans blocks, so a snapshot can be
    // taken mid-flight: without this the market would come back at payout_status 4 with no
    // cursor or accumulators — wedged forever, and its escrow would vanish from the invariant.
    EXPORT_INDEX(pm_settlement_index,     pm_settlement_object,     "pm_settlement")
    EXPORT_INDEX(pm_creator_ban_index,    pm_creator_ban_object,    "pm_creator_ban")

    // NON-consensus PM metadata (titles/images/tags/event). Serialized only when the operator opts
    // in AND the prediction_market_api plugin is loaded (so the index actually exists). Absent from
    // the snapshot => importers fall back to rebuilding meta from pm_create_market ops.
    if (include_pm_meta && db.has_index<pm_market_meta_index>()) {
        EXPORT_INDEX(pm_market_meta_index, pm_market_meta_object, "pm_market_meta")
    }

    #undef EXPORT_INDEX

    {
        detail::index_cursor_exporter cursors{db, {}};
        detail::for_each_chain_index(cursors);
        state("index_next_id", fc::variant_object(cursors.out));
    }

    return state;
}

void snapshot_plugin::plugin_impl::create_snapshot(const fc::path& output_path, std::function<void()> after_db_read) {
    cancel_snapshot_requested.store(false, std::memory_order_relaxed);
    ilog(CLOG_GREEN "Creating snapshot at ${path}..." CLOG_RESET, ("path", output_path.string()));

    // Phase 1: read database state under a read lock.
    // We capture everything that needs the DB into local variables, then
    // release the lock so block processing can resume ASAP.  Compression
    // and file I/O operate on the captured data and need no lock.
    snapshot_header header;
    fc::mutable_variant_object state;
    uint32_t snapshot_head_block_num = 0;
    auto read_start = fc::time_point::now();

    db.with_strong_read_lock([&]() {
        uint32_t lib = db.last_non_undoable_block_num();
        uint32_t head = db.head_block_num();
        snapshot_head_block_num = head;

        header.version = SNAPSHOT_FORMAT_VERSION;
        header.chain_id = db.get_chain_id();
        header.snapshot_block_num = head;
        header.snapshot_block_id = db.head_block_id();
        header.snapshot_block_time = db.head_block_time();
        header.last_irreversible_block_num = lib;
        header.snapshot_creation_time = fc::time_point_sec(fc::time_point::now());

        ilog(CLOG_GREEN "Snapshot at block ${b} (LIB: ${lib})" CLOG_RESET, ("b", head)("lib", lib));

        state = serialize_state();

        // Build object counts
        for (auto itr = state.begin(); itr != state.end(); ++itr) {
            if (itr->value().is_array()) {
                header.object_counts[itr->key()] = static_cast<uint32_t>(itr->value().get_array().size());
            }
        }
    });

    auto read_elapsed = double((fc::time_point::now() - read_start).count()) / 1000000.0;
    ilog(CLOG_GREEN "Snapshot DB read completed in ${t} sec, lock released" CLOG_RESET, ("t", read_elapsed));

    // Resume P2P immediately after lock release — block fetch below is disk I/O only.
    if (after_db_read) {
        after_db_read();
    }

    // fetch_block_by_number reads from block_log (disk), not from chainbase —
    // no need to hold the read lock for this.
    {
        auto fetch_start = fc::time_point::now();
        auto head_block = db.fetch_block_by_number(snapshot_head_block_num);
        auto fetch_ms = (fc::time_point::now() - fetch_start).count() / 1000;
        if (fetch_ms > 200000LL) {
            wlog("Snapshot: fetch_block_by_number(${n}) took ${ms}ms", ("n", snapshot_head_block_num)("ms", fetch_ms / 1000));
        }
        if (head_block.valid()) {
            fc::variant block_var;
            fc::to_variant(*head_block, block_var);
            state["fork_db_head_block"] = std::move(block_var);
        } else {
            wlog("Snapshot: head block ${n} is not in block_log; the snapshot has no fork_db_head_block and a post-HF15 node will refuse to load it",
                 ("n", snapshot_head_block_num));
        }
    }

    // Check if snapshot was cancelled during serialization
    if (cancel_snapshot_requested.load(std::memory_order_relaxed)) {
        wlog("Snapshot creation cancelled (serialization was interrupted), skipping file write");
        return;
    }

    // Phase 2: compression + file I/O — no database lock needed.
    write_snapshot_to_file(output_path, std::move(header), std::move(state));
    update_snapshot_cache(output_path);
}

void snapshot_plugin::plugin_impl::write_snapshot_to_file(
        const fc::path& output_path,
        snapshot_header header,
        fc::mutable_variant_object state) {
    auto start = fc::time_point::now();

    // Compute checksum of serialized state. The JSON of the state is only needed to hash it:
    // on a node carrying ~48k prediction markets it is hundreds of megabytes, and it used to
    // stay alive until the end of this function, i.e. through the whole second serialization
    // and compression. Release it right after the hash (swap with an empty string, so the
    // buffer actually goes away instead of waiting for the scope to end).
    std::string state_json = fc::json::to_string(state);

    // Fill in the checksum
    header.payload_checksum = fc::sha256::hash(state_json.data(), state_json.size());
    std::string().swap(state_json);

    // Build final snapshot object
    fc::mutable_variant_object snapshot;
    fc::variant header_var;
    fc::to_variant(header, header_var);
    snapshot["header"] = std::move(header_var);
    snapshot["state"] = std::move(state);

    // Write to file with zlib compression.
    // `variant(mutable_variant_object)` takes its argument BY VALUE, so a plain
    // `fc::variant(snapshot)` COPIES the whole state tree — on the testnet stand that is
    // ~1.1 GB of extra live objects at the peak, right next to the JSON string. Move it
    // instead: the tree is not used again after this line.
    std::string snapshot_json = fc::json::to_string(fc::variant(std::move(snapshot)));

    auto compress_start = fc::time_point::now();
    std::string compressed = fc::zlib_compress(snapshot_json);
    auto compress_elapsed = double((fc::time_point::now() - compress_start).count()) / 1000000.0;

    ilog(CLOG_GREEN "Compressed snapshot: ${orig} -> ${comp} bytes (${ratio}%, ${time} sec)" CLOG_RESET,
        ("orig", snapshot_json.size())
        ("comp", compressed.size())
        ("ratio", 100 - (compressed.size() * 100 / snapshot_json.size()))
        ("time", compress_elapsed));

    // Write to a sibling `.part` file and rename it into place when complete: a reader
    // (admin download, another snapshot picker) must never see a half-written
    // `snapshot-block-*.vizjson` and mistake it for a usable snapshot. The `.part`
    // extension is invisible to list_snapshots()/find_latest_snapshot() by design.
    std::string tmp_path = output_path.string() + ".part";
    std::ofstream out(tmp_path, std::ios::binary);
    if (!out.is_open()) {
        // Try to create parent directory
        auto parent = output_path.parent_path();
        if (!parent.string().empty() && !boost::filesystem::exists(parent)) {
            boost::filesystem::create_directories(parent);
            ilog(CLOG_GREEN "Created snapshot directory: ${d}" CLOG_RESET, ("d", parent.string()));
            out.open(tmp_path, std::ios::binary);
        }
    }
    FC_ASSERT(out.is_open(), "Failed to open snapshot file for writing: ${p}", ("p", tmp_path));
    out.write(compressed.data(), compressed.size());
    out.flush();
    out.close();
    FC_ASSERT(!out.fail(), "Failed to write snapshot file: ${p}", ("p", tmp_path));

#ifndef _WIN32
    // fsync to ensure data is persisted to disk before we report success
    int fd = ::open(tmp_path.c_str(), O_RDONLY);
    if (fd >= 0) {
#ifdef __APPLE__
        // macOS has no fdatasync. F_FULLFSYNC is Apple's documented equivalent
        // and additionally flushes the drive's own write cache, which plain
        // fsync on macOS does not.
        ::fcntl(fd, F_FULLFSYNC);
#else
        ::fdatasync(fd);
#endif
        ::close(fd);
    }
#endif

    boost::system::error_code rename_ec;
    boost::filesystem::rename(tmp_path, output_path, rename_ec);
    if (rename_ec) {
        // Windows' rename does not replace an existing target; keep the old overwrite
        // semantics of the direct write by removing it first and retrying once.
        boost::system::error_code ignore_ec;
        boost::filesystem::remove(output_path, ignore_ec);
        boost::filesystem::rename(tmp_path, output_path, rename_ec);
    }
    if (rename_ec) {
        boost::system::error_code ignore_ec;
        boost::filesystem::remove(tmp_path, ignore_ec);
        FC_ASSERT(false, "Failed to move snapshot into place: ${p}: ${e}",
                  ("p", output_path.string())("e", rename_ec.message()));
    }

    auto end = fc::time_point::now();
    ilog(CLOG_GREEN "Snapshot created successfully: ${path} (${size} bytes compressed, ${time} sec)" CLOG_RESET,
        ("path", output_path.string())
        ("size", compressed.size())
        ("time", double((end - start).count()) / 1000000.0));

    // Give the pages back to the OS. Freeing a tree of a few hundred thousand small objects
    // leaves glibc arenas fragmented: the memory IS free, but no arena end is wholly free, so
    // malloc_trim(0) — which the webserver calls every minute — used to return nothing and the
    // RSS stayed at the peak (measured 20.11.2026 on the testnet stand: +2.26 GB peak, +1.4 GB
    // retained for 30+ minutes, ten 128 MB anon regions fully resident). Trimming here, while
    // we know exactly what was just freed, is the cheap and local fix; the line is logged only
    // when it actually returns something, so the log stays honest either way.
    release_snapshot_heap("snapshot export");

    // Note: cache update is the caller's responsibility
    // (to avoid duplicate updates when callers already call update_snapshot_cache)
}

void snapshot_plugin::plugin_impl::update_snapshot_cache(const fc::path& snap_path) {
    try {
        // Skip if cache already matches this exact file (same path + size)
        uint64_t existing_size = 0;
        if (cached_snap_path == snap_path.string()) {
            std::ifstream quick_check(snap_path.string(), std::ios::binary | std::ios::ate);
            if (quick_check.is_open()) {
                existing_size = static_cast<uint64_t>(quick_check.tellg());
                quick_check.close();
            }
            if (existing_size > 0 && existing_size == cached_snap_size) {
                dlog("Snapshot cache already up-to-date for ${p}, skipping redundant update", ("p", snap_path.string()));
                return;
            }
        }

        std::ifstream in(snap_path.string(), std::ios::binary);
        if (!in.is_open()) return;

        // Stream-compute checksum in 1 MB chunks
        fc::sha256::encoder enc;
        uint64_t file_size = 0;
        std::vector<char> buf(1048576);  // heap: macOS secondary threads get a 512 KB stack
        while (in.good()) {
            in.read(buf.data(), buf.size());
            auto n = in.gcount();
            if (n > 0) {
                enc.write(buf.data(), static_cast<uint32_t>(n));
                file_size += n;
            }
        }
        in.close();

        // Parse block number from filename
        uint32_t block_num = 0;
        std::string filename = snap_path.filename().string();
        auto pos = filename.find("snapshot-block-");
        if (pos != std::string::npos) {
            try {
                std::string num_str = filename.substr(pos + 15);
                auto dot_pos = num_str.find('.');
                if (dot_pos != std::string::npos) num_str = num_str.substr(0, dot_pos);
                block_num = static_cast<uint32_t>(std::stoul(num_str));
            } catch (...) {}
        }

        cached_snap_path = snap_path.string();
        cached_snap_size = file_size;
        cached_snap_checksum = enc.result();
        cached_snap_block_num = block_num;
        ilog(CLOG_GREEN "Snapshot cache updated: block ${b}, size ${s}, checksum ${c}" CLOG_RESET,
             ("b", block_num)("s", file_size)("c", std::string(cached_snap_checksum)));
    } catch (const std::exception& e) {
        wlog("Failed to update snapshot cache: ${e}", ("e", e.what()));
    }
}

void snapshot_plugin::plugin_impl::load_snapshot(const fc::path& input_path) {
    ilog(CLOG_ORANGE "Loading snapshot from ${path}..." CLOG_RESET, ("path", input_path.string()));
    std::cerr << "   Loading snapshot from " << input_path.string() << "...\n";

    auto start = fc::time_point::now();

    // Read file
    std::cerr << "   Reading snapshot file...\n";
    std::ifstream in(input_path.string(), std::ios::binary);
    FC_ASSERT(in.is_open(), "Failed to open snapshot file: ${p}", ("p", input_path.string()));

    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();

    std::cerr << "   Read " << (content.size() / 1048576) << " MB from file\n";
    ilog(CLOG_ORANGE "Read ${size} bytes from snapshot file" CLOG_RESET, ("size", content.size()));

    // Decompress zlib
    std::cerr << "   Decompressing...\n";
    auto decompress_start = fc::time_point::now();
    std::string json_content = fc::zlib_decompress(content);
    auto decompress_elapsed = double((fc::time_point::now() - decompress_start).count()) / 1000000.0;

    // Save compressed size before freeing to reduce peak memory usage
    auto compressed_size = content.size();
    content.clear();
    content.shrink_to_fit();

    ilog(CLOG_ORANGE "Decompressed snapshot: ${comp} -> ${orig} bytes (${time} sec)" CLOG_RESET,
        ("comp", compressed_size)
        ("orig", json_content.size())
        ("time", decompress_elapsed));
    std::cerr << "   Decompressed: " << (compressed_size / 1048576) << " MB -> "
              << (json_content.size() / 1048576) << " MB (" << decompress_elapsed << " sec)\n";

    // Parse JSON
    std::cerr << "   Parsing JSON (" << (json_content.size() / 1048576) << " MB)...\n";
    ilog(CLOG_ORANGE "Parsing JSON (${size} bytes)..." CLOG_RESET, ("size", json_content.size()));
    auto json_parse_start = fc::time_point::now();
    fc::variant snapshot_var;
    try {
        snapshot_var = fc::json::from_string(json_content);
    } catch (const fc::exception& e) {
        auto json_parse_elapsed = double((fc::time_point::now() - json_parse_start).count()) / 1000000.0;
        elog("JSON parsing failed after ${t} sec: ${e}", ("t", json_parse_elapsed)("e", e.to_detail_string()));
        std::cerr << "   ERROR: JSON parsing failed after " << json_parse_elapsed << " sec: " << e.what() << "\n";
        throw;
    } catch (const std::exception& e) {
        auto json_parse_elapsed = double((fc::time_point::now() - json_parse_start).count()) / 1000000.0;
        elog("JSON parsing failed after ${t} sec (std): ${e}", ("t", json_parse_elapsed)("e", e.what()));
        std::cerr << "   ERROR: JSON parsing failed after " << json_parse_elapsed << " sec: " << e.what() << "\n";
        throw;
    }
    auto json_parse_elapsed = double((fc::time_point::now() - json_parse_start).count()) / 1000000.0;
    ilog(CLOG_ORANGE "JSON parsed successfully in ${t} sec" CLOG_RESET, ("t", json_parse_elapsed));
    std::cerr << "   JSON parsed in " << json_parse_elapsed << " sec\n";
    FC_ASSERT(snapshot_var.is_object(), "Snapshot file is not a valid JSON object");

    // Free decompressed JSON immediately after parsing to reduce peak memory.
    // For large snapshots, json_content can be hundreds of MB that would
    // otherwise stay alive alongside the parsed variant tree.
    json_content.clear();
    json_content.shrink_to_fit();

    auto snapshot = snapshot_var.get_object();

    // Parse and validate header
    snapshot_header header;
    fc::from_variant(snapshot["header"], header);

    FC_ASSERT(header.version == SNAPSHOT_FORMAT_VERSION,
        "Unsupported snapshot version: ${v} (expected ${e})",
        ("v", header.version)("e", SNAPSHOT_FORMAT_VERSION));

    FC_ASSERT(header.chain_id == db.get_chain_id(),
        "Chain ID mismatch: snapshot=${s}, node=${n}",
        ("s", std::string(header.chain_id))("n", std::string(db.get_chain_id())));

    ilog(CLOG_ORANGE "Snapshot header validated: block=${b}, LIB=${lib}, chain_id=${cid}" CLOG_RESET,
        ("b", header.snapshot_block_num)("lib", header.last_irreversible_block_num)
        ("cid", std::string(header.chain_id)));
    std::cerr << "   Snapshot: block " << header.snapshot_block_num
              << ", LIB " << header.last_irreversible_block_num << "\n";

    // Last line of defence against a silent rewind. The import below promotes the
    // snapshot head to LIB and wipes every object above it, so a file older than our own
    // final state takes back committed blocks without any error at import time: the node
    // only starts failing later, when the next block is refused (mainnet 31.10.2026 — the
    // stalled-sync recovery rewound nodes to 84792000 while their LIB was 84792899, and the
    // fork was discovered by a minority-fork alarm an hour later).
    // The download path filters peers by this floor in phase 1, but that is not enough:
    // --snapshot, --snapshot-auto-latest and the hot-reload callback reach load_snapshot()
    // directly, and the peer's advertised block number is not the number inside the file.
    // Operator override: --allow-snapshot-rewind.
    const uint32_t own_floor = detail::read_own_snapshot_floor(db);
    if (!allow_snapshot_rewind && !snapshot_ahead_of_floor(own_floor, header.snapshot_block_num)) {
        elog("Refusing to import snapshot at block ${b}: this node already has head/LIB ${f}",
             ("b", header.snapshot_block_num)("f", own_floor));
        std::cerr << "   Snapshot refused: block " << header.snapshot_block_num
                  << " is not ahead of our head/LIB " << own_floor << "\n";
        FC_THROW_EXCEPTION(snapshot_rewind_refused,
            "Refusing to import snapshot at block ${b}: this node already has head/LIB ${f}, "
            "so the import would rewind final state. Pass --allow-snapshot-rewind to override.",
            ("b", header.snapshot_block_num)("f", own_floor));
    }

    // Validate checksum
    std::cerr << "   Validating snapshot checksum...\n";
    std::string state_json = fc::json::to_string(snapshot["state"]);
    auto computed_checksum = fc::sha256::hash(state_json.data(), state_json.size());
    FC_ASSERT(computed_checksum == header.payload_checksum,
        "Snapshot checksum mismatch: computed=${c}, header=${h}",
        ("c", std::string(computed_checksum))("h", std::string(header.payload_checksum)));
    ilog(CLOG_ORANGE "Snapshot checksum verified" CLOG_RESET);
    std::cerr << "   Snapshot checksum verified OK\n";

    // Free the re-serialized state JSON immediately after checksum verification
    // to reduce peak memory. state_json is a full copy of the state that is
    // no longer needed once the checksum is verified.
    state_json.clear();
    state_json.shrink_to_fit();

    const auto& state = snapshot["state"].get_object();
    // Reject incomplete HF15 exports before a hot reload destroys existing state.
    FC_ASSERT(state.contains("hardfork_property") && state["hardfork_property"].is_array() &&
              state["hardfork_property"].get_array().size() == 1 &&
              state["hardfork_property"].get_array().front().is_object() &&
              state["hardfork_property"].get_array().front().get_object().contains("last_hardfork"),
              "Snapshot requires exactly one hardfork_property marker");
    const auto marker = header.object_counts.find("hardfork_property");
    FC_ASSERT(marker != header.object_counts.end() && marker->second == 1,
              "Snapshot hardfork_property count mismatch");
    if (state["hardfork_property"].get_array().front()["last_hardfork"].as_uint64() >= CHAIN_HARDFORK_15) {
        for (const char* section : {"agent_permission", "key_history"}) {
            FC_ASSERT(state.contains(section) && state[section].is_array(),
                      "Post-HF15 snapshot lacks ${s} section", ("s", section));
            const auto count = header.object_counts.find(section);
            FC_ASSERT(count != header.object_counts.end() &&
                      count->second == state[section].get_array().size(),
                      "Post-HF15 snapshot ${s} count mismatch", ("s", section));
        }
        FC_ASSERT(state.contains("fork_db_head_block"),
                  "Post-HF15 snapshot lacks signed head block anchor");
    }
    if (state.contains("fork_db_head_block")) {
        const auto head = state["fork_db_head_block"].as<signed_block>();
        FC_ASSERT(head.id() == header.snapshot_block_id &&
                  head.block_num() == header.snapshot_block_num &&
                  head.timestamp == header.snapshot_block_time,
                  "Snapshot embedded head block does not match header anchor");
    }

    // Import objects in dependency order
    std::cerr << "   Importing state into database...\n";
    // Importing a large state holds the write lock for a long time; tell the
    // deadlock watchdog not to mistake it for a wedged writer.
    chainbase::database::expected_long_write_guard long_write_guard(db);
    // Set once the database is no longer the previous one: from here on a failure leaves a
    // PARTIAL state, and callers must not resume block processing on it (see
    // snapshot_import_left_partial_state).
    bool state_cleared = false;
    db.with_strong_write_lock([&]() {
        try {
        // Clear ALL existing multi-instance objects before importing.
        // This is critical for the hot-reload path (stalled sync detection)
        // where load_snapshot() is called on an already-populated database.
        // For initial load (fresh DB from open_from_snapshot), these indexes
        // are empty and the loops are no-ops.
        //
        // init_genesis() creates initial accounts, authorities, validators, and metadata
        // that would conflict with the snapshot's objects. Singletons (dgp, validator_schedule,
        // hardfork_property) and block_summaries are handled separately (modify-in-place).
        {
            ilog(CLOG_ORANGE "Clearing existing objects before snapshot import..." CLOG_RESET);
            const auto& acc_idx = db.get_index<account_index>().indices();
            while (!acc_idx.empty()) { db.remove(*acc_idx.begin()); }

            const auto& auth_idx = db.get_index<account_authority_index>().indices();
            while (!auth_idx.empty()) { db.remove(*auth_idx.begin()); }

            const auto& wit_idx = db.get_index<validator_index>().indices();
            while (!wit_idx.empty()) { db.remove(*wit_idx.begin()); }

            const auto& meta_idx = db.get_index<account_metadata_index>().indices();
            while (!meta_idx.empty()) { db.remove(*meta_idx.begin()); }

            // Also clear all other multi-instance object types that may exist
            // from a previous snapshot (hot-reload path). These are no-ops on
            // a fresh database.
            const auto& wv_idx = db.get_index<validator_vote_index>().indices();
            while (!wv_idx.empty()) { db.remove(*wv_idx.begin()); }

            const auto& bs_idx = db.get_index<block_summary_index>().indices();
            while (!bs_idx.empty()) { db.remove(*bs_idx.begin()); }

            const auto& cnt_idx = db.get_index<content_index>().indices();
            while (!cnt_idx.empty()) { db.remove(*cnt_idx.begin()); }

            const auto& cv_idx = db.get_index<content_vote_index>().indices();
            while (!cv_idx.empty()) { db.remove(*cv_idx.begin()); }

            const auto& bpv_idx = db.get_index<validator_confirmation_index>().indices();
            while (!bpv_idx.empty()) { db.remove(*bpv_idx.begin()); }

            const auto& tx_idx = db.get_index<transaction_index>().indices();
            while (!tx_idx.empty()) { db.remove(*tx_idx.begin()); }

            const auto& vd_idx = db.get_index<vesting_delegation_index>().indices();
            while (!vd_idx.empty()) { db.remove(*vd_idx.begin()); }

            const auto& vde_idx = db.get_index<vesting_delegation_expiration_index>().indices();
            while (!vde_idx.empty()) { db.remove(*vde_idx.begin()); }

            const auto& fvd_idx = db.get_index<fix_vesting_delegation_index>().indices();
            while (!fvd_idx.empty()) { db.remove(*fvd_idx.begin()); }

            const auto& wvr_idx = db.get_index<withdraw_vesting_route_index>().indices();
            while (!wvr_idx.empty()) { db.remove(*wvr_idx.begin()); }

            const auto& esc_idx = db.get_index<escrow_index>().indices();
            while (!esc_idx.empty()) { db.remove(*esc_idx.begin()); }

            const auto& prop_idx = db.get_index<proposal_index>().indices();
            while (!prop_idx.empty()) { db.remove(*prop_idx.begin()); }

            const auto& ra_idx = db.get_index<required_approval_index>().indices();
            while (!ra_idx.empty()) { db.remove(*ra_idx.begin()); }

            const auto& cr_idx = db.get_index<committee_request_index>().indices();
            while (!cr_idx.empty()) { db.remove(*cr_idx.begin()); }

            const auto& cv2_idx = db.get_index<committee_vote_index>().indices();
            while (!cv2_idx.empty()) { db.remove(*cv2_idx.begin()); }

            const auto& inv_idx = db.get_index<invite_index>().indices();
            while (!inv_idx.empty()) { db.remove(*inv_idx.begin()); }

            const auto& ase_idx = db.get_index<award_shares_expire_index>().indices();
            while (!ase_idx.empty()) { db.remove(*ase_idx.begin()); }

            const auto& ps_idx = db.get_index<paid_subscription_index>().indices();
            while (!ps_idx.empty()) { db.remove(*ps_idx.begin()); }

            const auto& psb_idx = db.get_index<paid_subscribe_index>().indices();
            while (!psb_idx.empty()) { db.remove(*psb_idx.begin()); }

            const auto& wpe_idx = db.get_index<validator_penalty_expire_index>().indices();
            while (!wpe_idx.empty()) { db.remove(*wpe_idx.begin()); }

            const auto& ct_idx = db.get_index<content_type_index>().indices();
            while (!ct_idx.empty()) { db.remove(*ct_idx.begin()); }

            const auto& mah_idx = db.get_index<master_authority_history_index>().indices();
            while (!mah_idx.empty()) { db.remove(*mah_idx.begin()); }

            const auto& arr_idx = db.get_index<account_recovery_request_index>().indices();
            while (!arr_idx.empty()) { db.remove(*arr_idx.begin()); }

            const auto& cra_idx = db.get_index<change_recovery_account_request_index>().indices();
            while (!cra_idx.empty()) { db.remove(*cra_idx.begin()); }

            // HF14 PM objects
            const auto& pm_ora_idx  = db.get_index<pm_oracle_index>().indices();
            while (!pm_ora_idx.empty())  { db.remove(*pm_ora_idx.begin()); }
            const auto& pm_mkt_idx  = db.get_index<pm_market_index>().indices();
            while (!pm_mkt_idx.empty())  { db.remove(*pm_mkt_idx.begin()); }
            const auto& pm_out_idx  = db.get_index<pm_outcome_index>().indices();
            while (!pm_out_idx.empty())  { db.remove(*pm_out_idx.begin()); }
            const auto& pm_bet_idx  = db.get_index<pm_bet_index>().indices();
            while (!pm_bet_idx.empty())  { db.remove(*pm_bet_idx.begin()); }
            const auto& pm_liq_idx  = db.get_index<pm_liquidity_index>().indices();
            while (!pm_liq_idx.empty())  { db.remove(*pm_liq_idx.begin()); }
            const auto& pm_com_idx  = db.get_index<pm_commit_index>().indices();
            while (!pm_com_idx.empty())  { db.remove(*pm_com_idx.begin()); }
            const auto& pm_dsp_idx  = db.get_index<pm_dispute_index>().indices();
            while (!pm_dsp_idx.empty())  { db.remove(*pm_dsp_idx.begin()); }
            const auto& pm_dvt_idx  = db.get_index<pm_dispute_vote_index>().indices();
            while (!pm_dvt_idx.empty())  { db.remove(*pm_dvt_idx.begin()); }
            const auto& agent_idx = db.get_index<agent_permission_index>().indices();
            while (!agent_idx.empty()) { db.remove(*agent_idx.begin()); }
            const auto& history_idx = db.get_index<key_history_index>().indices();
            while (!history_idx.empty()) { db.remove(*history_idx.begin()); }
            const auto& pm_lpl_idx  = db.get_index<pm_lazy_pool_index>().indices();
            while (!pm_lpl_idx.empty())  { db.remove(*pm_lpl_idx.begin()); }
            const auto& pm_ldp_idx  = db.get_index<pm_lazy_deposit_index>().indices();
            while (!pm_ldp_idx.empty())  { db.remove(*pm_ldp_idx.begin()); }
            const auto& pm_lac_idx  = db.get_index<pm_lazy_allocation_index>().indices();
            while (!pm_lac_idx.empty())  { db.remove(*pm_lac_idx.begin()); }
            const auto& pm_lev_idx  = db.get_index<pm_leverage_position_index>().indices();
            while (!pm_lev_idx.empty())  { db.remove(*pm_lev_idx.begin()); }
            const auto& pm_cbn_idx  = db.get_index<pm_creator_ban_index>().indices();
            while (!pm_cbn_idx.empty())  { db.remove(*pm_cbn_idx.begin()); }
            // M1: exported/imported but previously missed here — leftover rows from a prior
            // snapshot conflict on by_id and abort the hot-reload import.
            const auto& pm_lwr_idx  = db.get_index<pm_lazy_withdraw_request_index>().indices();
            while (!pm_lwr_idx.empty())  { db.remove(*pm_lwr_idx.begin()); }
            const auto& pm_dcl_idx  = db.get_index<pm_deferred_claim_index>().indices();
            while (!pm_dcl_idx.empty())  { db.remove(*pm_dcl_idx.begin()); }
            const auto& pm_stl_idx  = db.get_index<pm_settlement_index>().indices();
            while (!pm_stl_idx.empty())  { db.remove(*pm_stl_idx.begin()); }
            if (db.has_index<pm_market_meta_index>()) { // non-consensus; absent without prediction_market_api
                const auto& pm_mtm_idx = db.get_index<pm_market_meta_index>().indices();
                while (!pm_mtm_idx.empty()) { db.remove(*pm_mtm_idx.begin()); }
            }

            ilog(CLOG_ORANGE "Existing objects cleared" CLOG_RESET);
            state_cleared = true;
        }

        // After all removes, undo sessions are empty (objects are gone).
        // undo_all() here is now a true no-op on all platforms — nothing
        // remains in the undo log to revert.
        db.undo_all();

        // CRITICAL - singleton objects (modify existing)
        if (state.contains("dynamic_global_property")) {
            detail::import_dynamic_global_properties(db, state["dynamic_global_property"].get_array());
            ilog(CLOG_ORANGE "Imported dynamic_global_property" CLOG_RESET);
        }
        if (state.contains("validator_schedule")) {
            detail::import_validator_schedule(db, state["validator_schedule"].get_array());
            ilog(CLOG_ORANGE "Imported validator_schedule" CLOG_RESET);
        } else if (state.contains("witness_schedule")) {
            // backward compat: old snapshots used "witness_schedule" key
            detail::import_validator_schedule(db, state["witness_schedule"].get_array());
            ilog(CLOG_ORANGE "Imported validator_schedule (from witness_schedule)" CLOG_RESET);
        }
        if (state.contains("hardfork_property")) {
            detail::import_hardfork_property(db, state["hardfork_property"].get_array());
            ilog(CLOG_ORANGE "Imported hardfork_property" CLOG_RESET);
        }

        // CRITICAL - multi-instance objects
        if (state.contains("account")) {
            auto n = detail::import_accounts(db, state["account"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} accounts" CLOG_RESET, ("n", n));
        }
        if (state.contains("account_authority")) {
            auto n = detail::import_account_authorities(db, state["account_authority"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} account authorities" CLOG_RESET, ("n", n));
        }
        if (state.contains("validator")) {
            auto n = detail::import_validators(db, state["validator"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} validators" CLOG_RESET, ("n", n));
        } else if (state.contains("witness")) {
            // backward compat: old snapshots used "witness" key
            auto n = detail::import_validators(db, state["witness"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} validators (from witness)" CLOG_RESET, ("n", n));
        }
        if (state.contains("validator_vote")) {
            auto n = detail::import_validator_votes(db, state["validator_vote"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} validator votes" CLOG_RESET, ("n", n));
            // Defensive fallback: validator_vote was present but empty; the snapshot may have
            // been produced from a chainbase DB with a type-enum mismatch (see export warning).
            // If an old witness_vote key also exists with data, use it to recover.
            if (n == 0 && state.contains("witness_vote")) {
                auto n2 = detail::import_validator_votes(db, state["witness_vote"].get_array());
                if (n2 > 0)
                    ilog(CLOG_ORANGE "Imported ${n} validator votes (recovered from witness_vote)" CLOG_RESET, ("n", n2));
            }
        } else if (state.contains("witness_vote")) {
            // backward compat: old snapshots used "witness_vote" key
            auto n = detail::import_validator_votes(db, state["witness_vote"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} validator votes (from witness_vote)" CLOG_RESET, ("n", n));
        }
        if (state.contains("block_summary")) {
            auto n = detail::import_block_summaries(db, state["block_summary"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} block summaries" CLOG_RESET, ("n", n));
        }
        if (state.contains("content")) {
            auto n = detail::import_contents(db, state["content"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} contents" CLOG_RESET, ("n", n));
        }
        if (state.contains("content_vote")) {
            auto n = detail::import_content_votes(db, state["content_vote"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} content votes" CLOG_RESET, ("n", n));
        }
        if (state.contains("block_post_validation")) {
            auto n = detail::import_block_post_validations(db, state["block_post_validation"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} block post validations" CLOG_RESET, ("n", n));
        }

        // IMPORTANT objects
        if (state.contains("transaction")) {
            auto n = detail::import_transactions(db, state["transaction"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} transactions" CLOG_RESET, ("n", n));
        }
        if (state.contains("vesting_delegation")) {
            auto n = detail::import_simple_objects<vesting_delegation_object, vesting_delegation_index>(db, state["vesting_delegation"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} vesting delegations" CLOG_RESET, ("n", n));
        }
        if (state.contains("vesting_delegation_expiration")) {
            auto n = detail::import_simple_objects<vesting_delegation_expiration_object, vesting_delegation_expiration_index>(db, state["vesting_delegation_expiration"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} vesting delegation expirations" CLOG_RESET, ("n", n));
        }
        if (state.contains("fix_vesting_delegation")) {
            auto n = detail::import_simple_objects<fix_vesting_delegation_object, fix_vesting_delegation_index>(db, state["fix_vesting_delegation"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} fix vesting delegations" CLOG_RESET, ("n", n));
        }
        if (state.contains("withdraw_vesting_route")) {
            auto n = detail::import_simple_objects<withdraw_vesting_route_object, withdraw_vesting_route_index>(db, state["withdraw_vesting_route"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} withdraw vesting routes" CLOG_RESET, ("n", n));
        }
        if (state.contains("escrow")) {
            auto n = detail::import_simple_objects<escrow_object, escrow_index>(db, state["escrow"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} escrows" CLOG_RESET, ("n", n));
        }
        if (state.contains("proposal")) {
            auto n = detail::import_proposals(db, state["proposal"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} proposals" CLOG_RESET, ("n", n));
        }
        if (state.contains("required_approval")) {
            auto n = detail::import_simple_objects<required_approval_object, required_approval_index>(db, state["required_approval"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} required approvals" CLOG_RESET, ("n", n));
        }
        if (state.contains("committee_request")) {
            auto n = detail::import_committee_requests(db, state["committee_request"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} committee requests" CLOG_RESET, ("n", n));
        }
        if (state.contains("committee_vote")) {
            auto n = detail::import_simple_objects<committee_vote_object, committee_vote_index>(db, state["committee_vote"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} committee votes" CLOG_RESET, ("n", n));
        }
        if (state.contains("invite")) {
            auto n = detail::import_invites(db, state["invite"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} invites" CLOG_RESET, ("n", n));
        }
        if (state.contains("award_shares_expire")) {
            auto n = detail::import_simple_objects<award_shares_expire_object, award_shares_expire_index>(db, state["award_shares_expire"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} award shares expire objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("paid_subscription")) {
            auto n = detail::import_paid_subscriptions(db, state["paid_subscription"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} paid subscriptions" CLOG_RESET, ("n", n));
        }
        if (state.contains("paid_subscribe")) {
            auto n = detail::import_simple_objects<paid_subscribe_object, paid_subscribe_index>(db, state["paid_subscribe"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} paid subscribes" CLOG_RESET, ("n", n));
        }
        if (state.contains("validator_penalty_expire")) {
            auto n = detail::import_validator_penalty_expire(db, state["validator_penalty_expire"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} validator penalty expire objects" CLOG_RESET, ("n", n));
        } else if (state.contains("witness_penalty_expire")) {
            // backward compat: old snapshots used "witness_penalty_expire" key
            auto n = detail::import_validator_penalty_expire(db, state["witness_penalty_expire"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} validator penalty expire objects (from witness_penalty_expire)" CLOG_RESET, ("n", n));
        }

        // OPTIONAL objects
        if (state.contains("content_type")) {
            auto n = detail::import_content_types(db, state["content_type"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} content types" CLOG_RESET, ("n", n));
        }
        if (state.contains("account_metadata")) {
            auto n = detail::import_account_metadata(db, state["account_metadata"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} account metadata objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("master_authority_history")) {
            auto n = detail::import_master_authority_history(db, state["master_authority_history"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} master authority history objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("account_recovery_request")) {
            auto n = detail::import_account_recovery_requests(db, state["account_recovery_request"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} account recovery requests" CLOG_RESET, ("n", n));
        }
        if (state.contains("change_recovery_account_request")) {
            auto n = detail::import_simple_objects<change_recovery_account_request_object, change_recovery_account_request_index>(db, state["change_recovery_account_request"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} change recovery account requests" CLOG_RESET, ("n", n));
        }

        // HF14 Prediction Market objects (absent from pre-HF14 snapshots)
        if (state.contains("pm_oracle")) {
            auto n = detail::import_pm_oracles(db, state["pm_oracle"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_oracle objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("pm_market")) {
            auto n = detail::import_pm_markets(db, state["pm_market"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_market objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("pm_outcome")) {
            auto n = detail::import_pm_outcomes(db, state["pm_outcome"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_outcome objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("pm_bet")) {
            auto n = detail::import_simple_objects<pm_bet_object, pm_bet_index>(db, state["pm_bet"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_bet objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("pm_liquidity")) {
            auto n = detail::import_simple_objects<pm_liquidity_object, pm_liquidity_index>(db, state["pm_liquidity"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_liquidity objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("pm_commit")) {
            auto n = detail::import_simple_objects<pm_commit_object, pm_commit_index>(db, state["pm_commit"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_commit objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("pm_dispute")) {
            auto n = detail::import_pm_disputes(db, state["pm_dispute"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_dispute objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("agent_permission")) {
            auto n = detail::import_agent_permissions(db, state["agent_permission"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} agent_permission objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("key_history")) {   // HF15: permanent key history, never pruned
            auto n = detail::import_simple_objects<key_history_object, key_history_index>(db, state["key_history"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} key_history objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("pm_dispute_vote")) {
            auto n = detail::import_simple_objects<pm_dispute_vote_object, pm_dispute_vote_index>(db, state["pm_dispute_vote"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_dispute_vote objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("pm_dispute")) {
            auto repaired = detail::reconcile_pm_dispute_ballots(db);
            if (repaired)
                ilog(CLOG_ORANGE "Rebuilt ballot counters on ${n} pm_dispute objects" CLOG_RESET, ("n", repaired));
        }
        if (state.contains("pm_lazy_pool")) {
            auto n = detail::import_simple_objects<pm_lazy_pool_object, pm_lazy_pool_index>(db, state["pm_lazy_pool"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_lazy_pool objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("pm_lazy_deposit")) {
            auto n = detail::import_simple_objects<pm_lazy_deposit_object, pm_lazy_deposit_index>(db, state["pm_lazy_deposit"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_lazy_deposit objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("pm_lazy_allocation")) {
            auto n = detail::import_simple_objects<pm_lazy_allocation_object, pm_lazy_allocation_index>(db, state["pm_lazy_allocation"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_lazy_allocation objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("pm_leverage_position")) {
            auto n = detail::import_simple_objects<pm_leverage_position_object, pm_leverage_position_index>(db, state["pm_leverage_position"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_leverage_position objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("pm_lazy_withdraw_request")) { // B2 (PR #124): restore pending withdrawals so the FIFO queue matches pm_lazy_pool.pending_withdrawals
            auto n = detail::import_simple_objects<pm_lazy_withdraw_request_object, pm_lazy_withdraw_request_index>(db, state["pm_lazy_withdraw_request"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_lazy_withdraw_request objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("pm_deferred_claim")) { // F1/#300: outcome-contingent early-exit claims (forward-only, no seed)
            auto n = detail::import_simple_objects<pm_deferred_claim_object, pm_deferred_claim_index>(db, state["pm_deferred_claim"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_deferred_claim objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("pm_settlement")) { // #432 D: resume a settlement that was in flight when the snapshot was taken
            auto n = detail::import_simple_objects<pm_settlement_object, pm_settlement_index>(db, state["pm_settlement"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_settlement objects" CLOG_RESET, ("n", n));
        }
        if (state.contains("pm_creator_ban")) {
            auto n = detail::import_simple_objects<pm_creator_ban_object, pm_creator_ban_index>(db, state["pm_creator_ban"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_creator_ban objects" CLOG_RESET, ("n", n));
        }
        // NON-consensus PM metadata: present only in snapshots taken with snapshot-include-pm-meta.
        // Guard on has_index so nodes without the prediction_market_api plugin skip it cleanly; when
        // absent the node rebuilds meta from pm_create_market ops (live seed + DLT backfill).
        if (state.contains("pm_market_meta") && db.has_index<pm_market_meta_index>()) {
            auto n = detail::import_pm_market_meta(db, state["pm_market_meta"].get_array());
            ilog(CLOG_ORANGE "Imported ${n} pm_market_meta objects" CLOG_RESET, ("n", n));
        }

        // Self-healing: detect validators with penalty_percent > 0 but no
        // corresponding expire records (orphaned penalties from incomplete
        // snapshot migration).  Reset them so counted_votes reflects true votes.
        {
            uint32_t healed = 0;
            const auto& val_idx = db.get_index<validator_index>().indices();
            const auto& pe_idx = db.get_index<validator_penalty_expire_index>().indices().get<by_account>();
            for (auto itr = val_idx.begin(); itr != val_idx.end(); ++itr) {
                if (itr->penalty_percent > 0) {
                    // Check if there are any matching expire records
                    auto pe_itr = pe_idx.find(itr->owner);
                    if (pe_itr == pe_idx.end()) {
                        // Orphaned penalty: no expire record exists
                        db.modify(*itr, [&](validator_object& w) {
                            wlog("Self-healing: validator '${v}' has penalty_percent=${p} but no expire records, resetting",
                                 ("v", w.owner)("p", w.penalty_percent));
                            w.penalty_percent = 0;
                            w.counted_votes = w.votes;
                        });
                        ++healed;
                    }
                }
            }
            if (healed > 0) {
                ilog(CLOG_ORANGE "Self-healing: reset ${n} orphaned validator penalties" CLOG_RESET, ("n", healed));
            }
        }

        // Set the chainbase revision to match the snapshot head block
        db.set_revision(header.snapshot_block_num);

        // Treat the snapshot head as irreversible: set LIB = head_block_num.
        // After snapshot import, fork_db only contains the head block.
        // If LIB < head, P2P synopsis starts from LIB and peers send us
        // blocks in the [LIB, head] range.  Those blocks can't link in
        // fork_db because their predecessors are missing, causing
        // unlinkable_block_exception and endless sync restarts.
        //
        // Setting LIB = head tells P2P "we have everything up to head"
        // so peers only send us blocks AFTER head, which link correctly
        // (their `previous` is the head block already in fork_db).
        //
        // This is safe because:
        //   - The snapshot comes from a trusted master; the state is
        //     authoritative.
        //   - By the time the slave processes the snapshot, those blocks
        //     are deep enough to be effectively irreversible.
        //   - In DLT mode we don't have block data for the LIB..head
        //     range anyway, so we couldn't switch forks even if we wanted to.
        {
            const auto& dgpo = db.get<dynamic_global_property_object>();
            uint32_t old_lib = dgpo.last_irreversible_block_num;
            db.modify(dgpo, [&](dynamic_global_property_object& obj) {
                obj.last_irreversible_block_num = obj.head_block_number;
                obj.last_irreversible_block_id = block_id_type();
                obj.last_irreversible_block_ref_num = 0;
                obj.last_irreversible_block_ref_prefix = 0;
            });
            // Commit all undo state up to the new LIB so chainbase
            // revisions are consistent and the undo stack is empty.
            db.commit(header.snapshot_block_num);
            ilog(CLOG_ORANGE "LIB promoted to head block ${h} (was ${old_lib}) for P2P sync" CLOG_RESET,
                 ("h", header.snapshot_block_num)("old_lib", old_lib));
            std::cerr << "   LIB promoted to head block " << header.snapshot_block_num
                      << " (was " << old_lib << ") for P2P sync\n";
        }

        // ── Post-import completeness / invariant verification (Finding A) ──
        // The payload_checksum only proves the download matches what the serving
        // node serialized; it cannot detect that the serving node serialized
        // INCOMPLETE state.  A single missing account on the serving side would
        // pass the checksum, import cleanly, and then wedge the node the moment a
        // canonical block references that account (the 2026-07-13 rpc.viz.cx
        // incident: out_of_range "viz-social-bot" at database.cpp get_account).
        //
        // SCOPE / LIMITATION: these are import-side sanity checks, NOT a full
        // state-integrity proof.  Check (1) reconciles live index sizes against
        // header.object_counts, so it catches a LOSSY IMPORT (serialized N,
        // imported M) — but NOT export-side incompleteness, because
        // header.object_counts is itself derived from the same serialized arrays
        // at export: a short export records the short count and reconciles
        // cleanly.  The real net for the incident class (an account missing
        // entirely on the serving side) is the referential check (2) below, and
        // only if a dangling reference survived.  A stronger value invariant
        // (dgp.current_supply vs summed balances/vesting/escrow) is the proper
        // export-side detector but is deferred: the chain's own
        // database::validate_invariants() is currently only declared, not
        // defined, and a hand-rolled partial accounting here would risk rejecting
        // VALID snapshots.  Tracked as follow-up.
        //
        // What these DO buy: a lossy import and gross referential holes become a
        // loud, retryable FC_ASSERT instead of silent bad-state acceptance — the
        // P2P-sync path then rejects the snapshot and retries another trusted peer.
        {
            uint32_t invariant_failures = 0;

            // (1) Per-section object-count reconciliation.  header.object_counts
            // is recorded at export from the serialized section-array sizes; every
            // multi-instance index is cleared before import (see clear block above),
            // so the live index size must equal the recorded count.  A mismatch
            // means the import silently dropped objects (lossy import only — see
            // the SCOPE note above for why this cannot see export-side gaps).
            auto expect_count = [&](const std::string& section, size_t actual) {
                auto itr = header.object_counts.find(section);
                if (itr == header.object_counts.end()) return;  // section absent from this snapshot
                if (itr->second != actual) {
                    elog(CLOG_RED "Snapshot completeness: section '${s}' count mismatch — "
                         "header=${h}, imported=${a}" CLOG_RESET,
                         ("s", section)("h", itr->second)("a", static_cast<uint32_t>(actual)));
                    ++invariant_failures;
                }
            };

            // NB: direct calls rather than a local #define/#undef.  This whole
            // block is the body of the db.with_strong_write_lock([&]{...}) lambda,
            // and with_strong_write_lock is itself a function-like macro — a
            // preprocessor directive inside a macro argument list is undefined
            // behavior (GCC silently drops the #define, leaving the section-check
            // macro undeclared and the build broken).
            expect_count("account", db.get_index<account_index>().indices().size());
            expect_count("account_authority", db.get_index<account_authority_index>().indices().size());
            expect_count("validator", db.get_index<validator_index>().indices().size());
            expect_count("validator_vote", db.get_index<validator_vote_index>().indices().size());
            expect_count("block_summary", db.get_index<block_summary_index>().indices().size());
            expect_count("content", db.get_index<content_index>().indices().size());
            expect_count("content_vote", db.get_index<content_vote_index>().indices().size());
            expect_count("block_post_validation", db.get_index<validator_confirmation_index>().indices().size());
            expect_count("transaction", db.get_index<transaction_index>().indices().size());
            expect_count("vesting_delegation", db.get_index<vesting_delegation_index>().indices().size());
            expect_count("vesting_delegation_expiration", db.get_index<vesting_delegation_expiration_index>().indices().size());
            expect_count("fix_vesting_delegation", db.get_index<fix_vesting_delegation_index>().indices().size());
            expect_count("withdraw_vesting_route", db.get_index<withdraw_vesting_route_index>().indices().size());
            expect_count("escrow", db.get_index<escrow_index>().indices().size());
            expect_count("proposal", db.get_index<proposal_index>().indices().size());
            expect_count("required_approval", db.get_index<required_approval_index>().indices().size());
            expect_count("committee_request", db.get_index<committee_request_index>().indices().size());
            expect_count("committee_vote", db.get_index<committee_vote_index>().indices().size());
            expect_count("invite", db.get_index<invite_index>().indices().size());
            expect_count("award_shares_expire", db.get_index<award_shares_expire_index>().indices().size());
            expect_count("paid_subscription", db.get_index<paid_subscription_index>().indices().size());
            expect_count("paid_subscribe", db.get_index<paid_subscribe_index>().indices().size());
            expect_count("validator_penalty_expire", db.get_index<validator_penalty_expire_index>().indices().size());
            expect_count("content_type", db.get_index<content_type_index>().indices().size());
            expect_count("account_metadata", db.get_index<account_metadata_index>().indices().size());
            expect_count("master_authority_history", db.get_index<master_authority_history_index>().indices().size());
            expect_count("account_recovery_request", db.get_index<account_recovery_request_index>().indices().size());
            expect_count("change_recovery_account_request", db.get_index<change_recovery_account_request_index>().indices().size());
            expect_count("agent_permission", db.get_index<agent_permission_index>().indices().size());
            expect_count("key_history", db.get_index<key_history_index>().indices().size());

            // (2) Referential integrity: every account_authority must reference an
            // existing account.  This is the exact invariant the wedge incident
            // violated (a canonical block referenced an account absent from state).
            {
                uint32_t dangling = 0;
                const auto& auth_idx = db.get_index<account_authority_index>().indices();
                for (auto itr = auth_idx.begin(); itr != auth_idx.end(); ++itr) {
                    if (db.find_account(itr->account) == nullptr) {
                        if (dangling < 20)
                            elog(CLOG_RED "Snapshot completeness: account_authority references missing "
                                 "account '${a}'" CLOG_RESET, ("a", itr->account));
                        ++dangling;
                    }
                }
                if (dangling > 0) {
                    elog(CLOG_RED "Snapshot completeness: ${n} account_authority record(s) reference "
                         "missing accounts" CLOG_RESET, ("n", dangling));
                    ++invariant_failures;
                }
            }

            // (3) Critical singletons must be present.
            if (db.find<dynamic_global_property_object>() == nullptr) {
                elog(CLOG_RED "Snapshot completeness: dynamic_global_property singleton missing" CLOG_RESET);
                ++invariant_failures;
            }
            if (db.find<validator_schedule_object>() == nullptr) {
                elog(CLOG_RED "Snapshot completeness: validator_schedule singleton missing" CLOG_RESET);
                ++invariant_failures;
            }
            if (db.find<hardfork_property_object>() == nullptr) {
                elog(CLOG_RED "Snapshot completeness: hardfork_property singleton missing" CLOG_RESET);
                ++invariant_failures;
            }

            // (4) SHARES conservation (Finding #4, the deferred value invariant).
            // dgp.total_vesting_shares must equal the sum of every account's OWN
            // vesting_shares. This is the export-side completeness net the count
            // reconciliation (1) cannot provide: an account missing from the export
            // that held vesting_shares drops the sum below the recorded total, which
            // is derived independently at inflation time — so a short export no
            // longer reconciles.
            //
            // Delegation is deliberately NOT summed. vesting_delegation_object /
            // fix_vesting_delegation_object / vesting_delegation_expiration_object
            // only redistribute vests already counted in the delegator's
            // account.vesting_shares (delegated_/received_vesting_shares net to zero
            // network-wide), so adding them would double-count. Gross account
            // vesting_shares IS the minted total the dgp tracks.
            {
                const auto& dgp = db.get_dynamic_global_properties();
                int64_t summed_vesting_shares = 0;
                const auto& acc_idx = db.get_index<account_index>().indices();
                for (auto itr = acc_idx.begin(); itr != acc_idx.end(); ++itr)
                    summed_vesting_shares += itr->vesting_shares.amount.value;

                const int64_t expected_vesting_shares = dgp.total_vesting_shares.amount.value;
                ilog(CLOG_ORANGE "Snapshot SHARES invariant: Sum(account.vesting_shares)=${s}, "
                     "dgp.total_vesting_shares=${e}, delta=${d}" CLOG_RESET,
                     ("s", summed_vesting_shares)("e", expected_vesting_shares)
                     ("d", summed_vesting_shares - expected_vesting_shares));
                if (summed_vesting_shares != expected_vesting_shares) {
                    elog(CLOG_RED "Snapshot completeness: SHARES conservation violated — summed "
                         "account vesting_shares (${s}) != dgp.total_vesting_shares (${e}); the "
                         "snapshot is missing accounts that held vesting stake" CLOG_RESET,
                         ("s", summed_vesting_shares)("e", expected_vesting_shares));
                    ++invariant_failures;
                }
            }

            // (5) TOKEN supply conservation. dgp.current_supply must equal the sum
            // of every locked and liquid TOKEN pool. Like (4), this catches
            // export-side incompleteness the count reconciliation cannot: an account
            // missing from the export that held a liquid balance drops the sum below
            // the independently-tracked current_supply.
            //
            // The BASE (chain-core) pools below were verified satoshi-exact (delta=0)
            // against six real mainnet snapshots spanning blocks 81334800–81620400 on
            // master (PR #126) — including the height-varying validator pending-reward
            // term. current_supply already includes validator pending_stakeholder_reward
            // (credited at inflation, moved into total_vesting_fund at create_vesting),
            // so it is summed here. Delegation objects and reward-tracking share_type
            // counters (curation/posting rewards, rshares) are NOT token pools.
            //
            // ── Prediction-Markets (PM) branch extension ─────────────────────────
            // PM is zero-sum: it never mints. A bet / liquidity / lazy-deposit /
            // commit-escrow / dispute-fee / oracle-insurance / leverage-collateral
            // moves TOKEN OUT of account.balance INTO a PM object field, so
            // current_supply still counts it but acc_balance no longer does. Those
            // PM-held pools must therefore be added, or the equality is off by exactly
            // the PM float. Minimal NON-OVERLAPPING holdings (duplicates excluded):
            //   bets      Σ pm_bet.amount                (market/outcome bets_sum & CPMM
            //                                             reserves are aggregates of these)
            //   user LPs  Σ pm_liquidity.amount WHERE provider != ""   (empty provider =
            //                                             lazy pool, already in allocated_balance)
            //   lazy pool free_balance + allocated_balance   (pm_lazy_deposit.principal is a
            //                                             per-depositor CLAIM on this = duplicate)
            //   commits   Σ pm_commit.escrow_amount
            //   disputes  Σ pm_dispute.dispute_fee
            //   forfeit   Σ pm_market.forfeit_pool
            //   insurance Σ pm_oracle.insurance
            //   leverage  Σ (collateral + loan)   (loan is debited from free_balance at
            //                                       open, so it is held in the position, not the pool)
            //
            // The PM accounting below is ENFORCED: any divergence increments
            // invariant_failures and fails the import (issue #127, after the leverage-exit
            // residual fix routed total_bet-cv to forfeit_pool). The status filters are the
            // held states from pm_objects.hpp; a filter that drops or double-counts a
            // holding shows up as a non-zero delta. The only tolerance is the optional
            // --snapshot-pm-legacy-residual anchor for frozen pre-fix testnet dust.
            {
                const auto& dgp = db.get_dynamic_global_properties();
                int64_t acc_balance = 0, acc_reserved = 0;
                const auto& acc_idx = db.get_index<account_index>().indices();
                for (auto itr = acc_idx.begin(); itr != acc_idx.end(); ++itr) {
                    acc_balance  += itr->balance.amount.value;
                    acc_reserved += itr->reserved_balance.amount.value;
                }
                int64_t escrow_balance = 0, escrow_fee = 0;
                const auto& esc_idx = db.get_index<escrow_index>().indices();
                for (auto itr = esc_idx.begin(); itr != esc_idx.end(); ++itr) {
                    escrow_balance += itr->token_balance.amount.value;
                    escrow_fee     += itr->pending_fee.amount.value;
                }
                int64_t invite_balance = 0;
                const auto& inv_idx = db.get_index<invite_index>().indices();
                for (auto itr = inv_idx.begin(); itr != inv_idx.end(); ++itr)
                    invite_balance += itr->balance.amount.value;
                int64_t validator_pending = 0;
                const auto& val_idx = db.get_index<validator_index>().indices();
                for (auto itr = val_idx.begin(); itr != val_idx.end(); ++itr)
                    validator_pending += itr->pending_stakeholder_reward.value;

                const int64_t vesting_fund   = dgp.total_vesting_fund.amount.value;
                const int64_t reward_fund    = dgp.total_reward_fund.amount.value;
                const int64_t committee_fund = dgp.committee_fund.amount.value;
                const int64_t base_token = acc_balance + acc_reserved
                    + escrow_balance + escrow_fee + invite_balance
                    + validator_pending + vesting_fund + reward_fund + committee_fund;

                // ── PM pools (enforced, see above) ──
                // Status codes are documented in pm_objects.hpp; each filter keeps only
                // the states in which the object still holds TOKEN.
                int64_t pm_bets = 0;
                {
                    const auto& idx = db.get_index<pm_bet_index>().indices();
                    for (auto itr = idx.begin(); itr != idx.end(); ++itr)
                        if (itr->status == 0 || itr->status == 5 || itr->status == 6) // active/queued/revealed-pending hold the stake
                            pm_bets += itr->amount.value;
                }
                int64_t pm_user_lp = 0;
                {
                    const auto& idx = db.get_index<pm_liquidity_index>().indices();
                    for (auto itr = idx.begin(); itr != idx.end(); ++itr)
                        if (itr->status == 0 && itr->provider.size() > 0)          // exclude empty-provider lazy LP (dup of allocated_balance)
                            pm_user_lp += itr->amount.value;
                }
                int64_t pm_lazy = 0;
                {
                    const auto& idx = db.get_index<pm_lazy_pool_index>().indices();
                    for (auto itr = idx.begin(); itr != idx.end(); ++itr)
                        pm_lazy += itr->free_balance.value + itr->allocated_balance.value;
                }
                int64_t pm_commit = 0;
                {
                    const auto& idx = db.get_index<pm_commit_index>().indices();
                    for (auto itr = idx.begin(); itr != idx.end(); ++itr)
                        if (itr->status == 0)                                       // escrow held only while committed
                            pm_commit += itr->escrow_amount.value;
                }
                int64_t pm_dispute = 0;
                {
                    const auto& idx = db.get_index<pm_dispute_index>().indices();
                    for (auto itr = idx.begin(); itr != idx.end(); ++itr)
                        if (itr->status == 0)                                       // fee held only while dispute open
                            pm_dispute += itr->dispute_fee.value;
                }
                int64_t pm_forfeit = 0;
                {
                    const auto& idx = db.get_index<pm_market_index>().indices();
                    for (auto itr = idx.begin(); itr != idx.end(); ++itr)
                        pm_forfeit += itr->forfeit_pool.value;                      // zeroed post-settlement
                }
                int64_t pm_insurance = 0;
                {
                    const auto& idx = db.get_index<pm_oracle_index>().indices();
                    for (auto itr = idx.begin(); itr != idx.end(); ++itr)
                        pm_insurance += itr->insurance.value;
                }
                int64_t pm_leverage = 0;
                {
                    const auto& idx = db.get_index<pm_leverage_position_index>().indices();
                    for (auto itr = idx.begin(); itr != idx.end(); ++itr)
                        if (itr->status == 0)                                       // collateral+loan held only while active
                            pm_leverage += itr->collateral.value + itr->loan.value;
                }
                // #432 D: a settlement spans blocks, so a snapshot can catch one mid-flight. Rows
                // already released no longer count above, and payouts already made are in account
                // balances — `escrow` is the difference and keeps the two sides equal at any block
                // boundary. SIGNED: phase 3 pays early-exit claims out of a pot whose rows are still
                // standing, so it is legitimately negative until phase 4 releases them.
                int64_t pm_settling = 0;
                {
                    const auto& idx = db.get_index<pm_settlement_index>().indices();
                    for (auto itr = idx.begin(); itr != idx.end(); ++itr)
                        pm_settling += itr->escrow.value;
                }
                const int64_t pm_token = pm_bets + pm_user_lp + pm_lazy + pm_commit
                    + pm_dispute + pm_forfeit + pm_insurance + pm_leverage + pm_settling;

                const int64_t summed_token = base_token + pm_token;
                const int64_t expected_supply = dgp.current_supply.amount.value;
                const int64_t pm_delta = summed_token - expected_supply;
                // ── issue #127: PM token supply invariant is now ENFORCED (satoshi-exact) after the
                // leverage-exit residual fix (route total_bet-cv → forfeit_pool). On a fresh chain the
                // PM accounting reconciles to 0.
                //
                // Anchor the check to a configurable legacy residual (default 0 = strict, satoshi-exact).
                // A testnet snapshot may carry frozen PRE-FIX leverage-exit dust that code cannot
                // retro-heal; the operator sets --snapshot-pm-legacy-residual to that known constant to
                // import that specific state while STILL catching any new divergence. Default 0 keeps
                // mainnet/fresh chains strict. (B1: PR #124 — was hardcoded -9079, fatal on healthy
                // chains. See journal 2026-07-15, q#199.)
                const int64_t PM_SUPPLY_LEGACY_RESIDUAL = pm_supply_legacy_residual;
                ilog(CLOG_ORANGE "Snapshot TOKEN invariant: "
                     "current_supply=${cs} vs summed=${sm} (base=${bt} + pm=${pm}), delta=${d}. "
                     "Base: acc_balance=${ab} acc_reserved=${ar} escrow_balance=${eb} escrow_fee=${ef} "
                     "invite_balance=${ib} validator_pending=${vp} vesting_fund=${vf} "
                     "reward_fund=${rf} committee_fund=${cf}. "
                     "PM: bets=${pb} user_lp=${pl} lazy=${plz} commit=${pc} dispute=${pd} "
                     "forfeit=${pf} insurance=${pi} leverage=${plv} settling=${pst}" CLOG_RESET,
                     ("cs", expected_supply)("sm", summed_token)("bt", base_token)("pm", pm_token)
                     ("d", summed_token - expected_supply)
                     ("ab", acc_balance)("ar", acc_reserved)("eb", escrow_balance)("ef", escrow_fee)
                     ("ib", invite_balance)("vp", validator_pending)("vf", vesting_fund)
                     ("rf", reward_fund)("cf", committee_fund)
                     ("pb", pm_bets)("pl", pm_user_lp)("plz", pm_lazy)("pc", pm_commit)
                     ("pd", pm_dispute)("pf", pm_forfeit)("pi", pm_insurance)("plv", pm_leverage)
                     ("pst", pm_settling));
                if (pm_delta != PM_SUPPLY_LEGACY_RESIDUAL) {
                    // ENFORCED (issue #127): after the leverage-exit residual fix the PM accounting
                    // is satoshi-exact, so any drift away from the expected residual is a genuine
                    // token divergence → fail import and re-sync from a trusted peer.
                    ++invariant_failures;
                    elog(CLOG_RED "Snapshot TOKEN supply invariant DIVERGED — summed (${sm}) != "
                         "current_supply (${cs}), delta=${d}, expected=${exp}, drift_from_anchor=${dr} "
                         "(base_delta=${bd}). PM accounting no longer reconciles; refusing corrupt state." CLOG_RESET,
                         ("sm", summed_token)("cs", expected_supply)("d", pm_delta)
                         ("exp", PM_SUPPLY_LEGACY_RESIDUAL)("dr", pm_delta - PM_SUPPLY_LEGACY_RESIDUAL)
                         ("bd", base_token - expected_supply));
                } else if (pm_delta != 0) {
                    // Matched the TEMP testnet anchor (frozen pre-fix legacy dust): tolerated, not a
                    // failure — but loudly remind that the anchor must be 0 for mainnet/fresh chains.
                    wlog(CLOG_ORANGE "Snapshot TOKEN invariant at legacy anchor: delta=${d} == "
                         "PM_SUPPLY_LEGACY_RESIDUAL (frozen pre-fix testnet dust). REMOVE the anchor "
                         "(set 0) before mainnet." CLOG_RESET, ("d", pm_delta));
                }
            }

            FC_ASSERT(invariant_failures == 0,
                "Snapshot import failed post-import invariant checks (${n} failure(s)); the snapshot "
                "is incomplete. Refusing to start on corrupt state — will retry another trusted peer.",
                ("n", invariant_failures));

            ilog(CLOG_ORANGE "Snapshot completeness checks passed (${a} accounts, ${w} validators)" CLOG_RESET,
                 ("a", db.get_index<account_index>().indices().size())
                 ("w", db.get_index<validator_index>().indices().size()));
        }

        // Two formats. No index_next_id section: written by an exporter before the cursors
        // travelled; every cursor stays at "highest stored id + 1", with a warning. A section:
        // it must be a map with an entry for every chain index, empty ones included.
        if (!state.contains("index_next_id")) {
            wlog("Snapshot carries no index cursors (written by an older node): ids of objects "
                 "created from here on may differ from the network's where the newest objects "
                 "of an index had been removed before the snapshot");
        } else {
            FC_ASSERT(state["index_next_id"].is_object(),
                      "Snapshot index_next_id is not a map of index cursors; refusing the import");
            const auto cursors = state["index_next_id"].get_object();
            detail::index_cursor_restorer restore{db, cursors, {}};
            detail::for_each_chain_index(restore);
            FC_ASSERT(restore.missing.empty(),
                      "Snapshot cursor map has no entry for ${m}; refusing an incomplete map",
                      ("m", restore.missing));
        }

        // Cursor integrity: after this import every index must be able to hand out ids that
        // collide with nothing it just stored. See verify_index_cursor() above.
        detail::verify_all_index_cursors(db, "after snapshot import");

        ilog(CLOG_ORANGE "All objects imported successfully" CLOG_RESET);
        detail::clear_partial_state_marker();
        } catch (const snapshot_import_left_partial_state& e) {
            throw;   // already named: nothing new to add, and the flag is what matters
        } catch (const fc::exception& e) {
            elog(CLOG_RED "Snapshot import failed with fc::exception: ${e}" CLOG_RESET, ("e", e.to_detail_string()));
            if (state_cleared)
                detail::mark_partial_state();
            if (state_cleared)
                FC_THROW_EXCEPTION(snapshot_import_left_partial_state,
                    "Snapshot import failed after the database was cleared: ${e}. The state is "
                    "partial — block processing must not resume on it.", ("e", e.to_detail_string()));
            throw;
        } catch (const std::exception& e) {
            elog(CLOG_RED "Snapshot import failed with std::exception: ${e}" CLOG_RESET, ("e", e.what()));
            if (state_cleared)
                detail::mark_partial_state();
            if (state_cleared)
                FC_THROW_EXCEPTION(snapshot_import_left_partial_state,
                    "Snapshot import failed after the database was cleared: ${e}. The state is "
                    "partial — block processing must not resume on it.", ("e", e.what()));
            throw;
        } catch (...) {
            elog(CLOG_RED "Snapshot import failed with unknown exception" CLOG_RESET);
            if (state_cleared)
                detail::mark_partial_state();
            if (state_cleared)
                FC_THROW_EXCEPTION(snapshot_import_left_partial_state,
                    "Snapshot import failed after the database was cleared (unknown exception). "
                    "The state is partial — block processing must not resume on it.");
            throw;
        }
    });

    // Seed fork_db with head block from snapshot.
    // Reset fork_db first to clear stale entries from a previous snapshot
    // (important for the hot-reload path during stalled sync detection).
    db.get_fork_db().reset();
    if (state.contains("fork_db_head_block")) {
        auto head_block = state["fork_db_head_block"].as<signed_block>();
        db.get_fork_db().start_block(head_block);
        ilog(CLOG_ORANGE "Fork database seeded with head block ${n}" CLOG_RESET, ("n", header.snapshot_block_num));

        // Persist the head block into dlt_block_log so that database::open()
        // can reconstruct fork_db on restart. Without this, a restart shortly
        // after snapshot import leaves fork_db empty (dlt_block_log does not
        // cover head), causing unlinkable_block_exception on any stale broadcast
        // block and stalling P2P sync.
        auto dlt_head = db.get_dlt_block_log().head();
        if (!dlt_head || dlt_head->block_num() < head_block.block_num()) {
            // If the existing dlt_block_log has blocks but there's a gap
            // between its head and the snapshot head, reset it first.
            // Otherwise append() asserts on index position mismatch.
            if (dlt_head) {
                uint32_t dlt_head_num = dlt_head->block_num();
                if (head_block.block_num() > dlt_head_num + 1) {
                    ilog(CLOG_ORANGE "DLT block log: gap detected (dlt_head=${dh}, snapshot_head=${sh}), resetting" CLOG_RESET,
                         ("dh", dlt_head_num)("sh", head_block.block_num()));
                    db.get_dlt_block_log().reset();
                }
            }
            db.get_dlt_block_log().append(head_block);
            db.get_dlt_block_log().flush();
            ilog(CLOG_ORANGE "DLT block log seeded with head block ${n}" CLOG_RESET, ("n", header.snapshot_block_num));
        }
    }

    auto end = fc::time_point::now();
    auto total_elapsed = double((end - start).count()) / 1000000.0;
    std::cerr << "   Snapshot loaded successfully in " << total_elapsed << " sec\n";
    ilog(CLOG_ORANGE "Snapshot loaded successfully in ${t} sec" CLOG_RESET, ("t", total_elapsed));
}

void snapshot_plugin::plugin_impl::on_applied_block(const graphene::protocol::signed_block& b) {
    uint32_t block_num = b.block_num();

    // Skip all processing while a snapshot reload is in progress.
    // During hot-reload, the database is being cleared and re-imported;
    // any attempt to access objects or schedule snapshots will cause
    // exceptions or inconsistent state.
    if (_snapshot_reloading.load(std::memory_order_acquire)) {
        return;
    }

    // A snapshot is in progress — blocks that arrive will be
    // deferred.  The snapshot holds a read lock and P2P block
    // processing is paused, so we cannot apply the block now.
    // The gap-fill logic in resume_block_processing() will request
    // any missing blocks from peers once the snapshot completes.
    // We intentionally do NOT cancel the snapshot: doing so wastes
    // the serialization work done so far and forces a retry later.
    // Empirical evidence shows push_block() is not starved by the
    // read lock (the master generated blocks just 3ms after the
    // snapshot started), so cancellation is unnecessary.
    if (snapshot_in_progress.load(std::memory_order_relaxed)) {
        dlog(SNAP_LOG_YELLOW "New block #${n} (validator ${w}) received while snapshot in progress \u2014 "
             "block will be processed after snapshot completes" SNAP_LOG_RESET,
             ("n", b.block_num())("w", b.validator));
    }

    // Update last block received time for stalled sync detection
    last_block_received_time = fc::time_point::now();
    _p2p_recovery_attempted = false;  // reset escalation guard on successful block

    // Skip snapshot creation while the node is still catching up via P2P sync.
    // The old heuristic (block_age > 60s) was unreliable: when catching up recent
    // blocks the age is < 60s, so snapshots would fire during sync, causing
    // read-lock timeouts that stall sync entirely.
    bool is_syncing = false;
    try {
        auto& chain_plug = appbase::app().get_plugin<graphene::plugins::chain::plugin>();
        is_syncing = chain_plug.is_syncing();
    } catch (...) {
        // Fallback: if chain plugin not available, use block age heuristic
        auto block_age = fc::time_point::now() - fc::time_point(b.timestamp);
        is_syncing = block_age > fc::seconds(60);
    }

    // Track sync-to-normal transition for cooldown.
    // After sync ends, more sync blocks may still be queued in the P2P pipeline.
    // Creating a snapshot immediately would hold a read lock for minutes, blocking
    // those queued blocks from acquiring write locks (cascading lock timeout).
    if (is_syncing) {
        sync_ended_at = fc::time_point();  // reset while syncing
    } else if (sync_ended_at == fc::time_point()) {
        sync_ended_at = fc::time_point::now();  // mark transition
    }

    bool too_soon_after_sync = (sync_ended_at != fc::time_point() &&
        fc::time_point::now() - sync_ended_at < fc::seconds(60));
    if (too_soon_after_sync) {
        // Defer all snapshot creation until sync pipeline has fully drained
        return;
    }

    // Helper lambda: check if local validator is scheduled to produce soon.
    // When returning true, also stores the slot time of the earliest upcoming
    // validator production in pending_snapshot_safe_after_time so the deferred
    // snapshot can wait until after that slot is filled.
    auto is_validator_producing_soon = [&]() -> bool {
        try {
            auto* validator_plug = appbase::app().find_plugin<graphene::plugins::validator_plugin::validator_plugin>();
            if (validator_plug != nullptr && validator_plug->get_state() == appbase::abstract_plugin::started) {
                bool soon = validator_plug->is_validator_scheduled_soon();
                if (soon) {
                    pending_snapshot_safe_after_time = validator_plug->get_next_validator_slot_time();
                }
                return soon;
            }
        } catch (...) {}
        return false;
    };

    // Helper lambda: schedule snapshot creation asynchronously so it does NOT
    // run inside the write-lock scope of push_block().  The snapshot only reads
    // the database, so it can safely use a read lock on a background thread.
    // This prevents the 3+ second snapshot from blocking the main thread and
    // causing read-lock timeouts for API / P2P threads.
    //
    // We use a dedicated fc::thread because fc::async() on the main thread
    // would never execute (main thread is in io_serv->run(), not the fc
    // fiber scheduler).
    auto schedule_async_snapshot = [&](const fc::path& output, const char* label) {
        if (snapshot_in_progress.exchange(true)) {
            wlog("Snapshot already in progress, skipping ${label} snapshot at ${p}", ("label", label)("p", output.string()));
            return;
        }
        // snapshot_thread is pre-created in plugin_startup(); constructing
        // an fc::thread here (inside with_weak_read_lock) would call p->wait()
        // and yield the fiber, causing a deadlock on Windows.
        FC_ASSERT(snapshot_thread, "snapshot_thread must be pre-created in plugin_startup()");

        // Pause P2P block processing SYNCHRONOUSLY before launching the async
        // task.  This lambda runs inside on_applied_block →
        // flush_pending_block_notifications → with_weak_read_lock, so no
        // concurrent push_block can hold the write lock right now.  Pausing
        // here guarantees that when the async snapshot thread acquires the
        // strong read lock, no push_block can race between our return and
        // the async thread startup (the p48 deadlock: ~110s write-lock
        // starvation caused by a 3ms scheduling gap).
        auto* p2p_plug = appbase::app().find_plugin<graphene::plugins::p2p::p2p_plugin>();
        if (p2p_plug && p2p_plug->get_state() == appbase::abstract_plugin::started) {
            p2p_plug->pause_block_processing();
        }

        ilog(CLOG_GREEN "Scheduling async ${label} snapshot: ${p}" CLOG_RESET, ("label", label)("p", output.string()));
        snapshot_future = snapshot_thread->async([this, output, label, p2p_plug]() {
            // Guard clears snapshot_in_progress on scope exit.
            // release() disables the destructor once the DB read lock drops —
            // compression and file I/O below don't block the write lock,
            // so the validator can produce as soon as the lock is released.
            struct flag_guard {
                std::atomic<bool>& flag;
                bool released = false;
                void release() { released = true; flag.store(false, std::memory_order_release); }
                ~flag_guard() { if (!released) flag.store(false, std::memory_order_release); }
            };
            flag_guard guard{snapshot_in_progress};

            // P2P is already paused synchronously by the caller (see above).

            bool p2p_resumed = false;
            try {
                create_snapshot(output, [&p2p_resumed, &guard, p2p_plug]() {
                    // DB read lock just dropped — resume P2P and unblock the validator.
                    // Compression and file I/O that follow don't hold any DB lock.
                    if (p2p_plug && p2p_plug->get_state() == appbase::abstract_plugin::started) {
                        p2p_plug->resume_block_processing();
                        p2p_resumed = true;
                    }
                    guard.release();
                    ilog("Snapshot DB read complete — block production unblocked, "
                         "compression/file-write continuing in background");
                });
                cleanup_old_snapshots();
            } catch (const fc::exception& e) {
                elog("Failed to create ${label} snapshot: ${e}", ("label", label)("e", e.to_detail_string()));
            } catch (const std::exception& e) {
                elog("Failed to create ${label} snapshot: ${e}", ("label", label)("e", e.what()));
            } catch (...) {
                elog("Failed to create ${label} snapshot: unknown exception", ("label", label));
            }

            // Safety resume: if create_snapshot threw before the callback
            // (e.g. during DB read), P2P is still paused and flag still set.
            if (!p2p_resumed && p2p_plug && p2p_plug->get_state() == appbase::abstract_plugin::started) {
                p2p_plug->resume_block_processing();
            }
            // flag_guard destructor: no-op if callback ran (guard.released==true),
            // clears flag on exception path (guard.released==false).
        }, "async_snapshot");
    };

    // Handle deferred (pending) snapshot from a previous block.
    // The validator check was already performed once when the snapshot was originally
    // deferred. We do NOT re-check is_validator_producing_soon() here to avoid an
    // infinite deferral loop where the validator is always scheduled soon.
    //
    // We wait for a block to be applied that is STRICTLY AFTER the validator slot
    // we deferred for: head_block_time() > pending_snapshot_safe_after_time.
    //
    // Why strictly greater (not >=):
    //   The applied_block signal is dispatched synchronously inside _push_block,
    //   BEFORE generate_block() returns to the validator and BEFORE the validator
    //   calls p2p().broadcast_block(). If we fired the snapshot on the same block
    //   the local validator just produced, the snapshot read-lock could start
    //   before the produced block has been broadcast to peers.
    //
    //   Requiring head_block_time > slot_time means we wait until a SUBSEQUENT
    //   block is applied. That block is necessarily produced by another validator
    //   on top of ours, which proves our block was successfully produced, applied
    //   locally, and propagated through the network. Only then is it safe to
    //   start the snapshot read pass.
    //
    //   Cost: ~one block interval of additional delay, but only when the local
    //   validator was the deferral target. When we are not the producer, the
    //   snapshot fires immediately at the originating block (no deferral path).
    if (snapshot_pending && !is_syncing) {
        // If safe_after_time is epoch (lookup failed), fire immediately as fallback.
        bool safe_to_fire = (pending_snapshot_safe_after_time == fc::time_point_sec()) ||
                            (db.head_block_time() > pending_snapshot_safe_after_time);
        if (safe_to_fire) {
            fc::path output(pending_snapshot_path);
            snapshot_pending = false;
            pending_snapshot_path.clear();
            pending_snapshot_safe_after_time = fc::time_point_sec();
            ilog(CLOG_GREEN "Creating deferred snapshot now (validator slot passed and block broadcast): ${p}" CLOG_RESET, ("p", output.string()));
            schedule_async_snapshot(output, "deferred");
        } else {
            dlog("Deferred snapshot waiting for block strictly after validator slot ${t} (head_block_time=${h})",
                 ("t", pending_snapshot_safe_after_time)("h", db.head_block_time()));
        }
    }

    // Check --snapshot-at-block: one-time snapshot at exact block
    if (snapshot_at_block > 0 && block_num == snapshot_at_block && !is_syncing) {
        fc::path output;
        if (!create_snapshot_path.empty()) {
            output = fc::path(create_snapshot_path);
        } else {
            output = fc::path(snapshot_dir) / ("snapshot-block-" + std::to_string(block_num) + ".vizjson");
        }
        if (is_validator_producing_soon()) {
            ilog(CLOG_GREEN "Deferring snapshot-at-block ${b}: validator scheduled to produce next block" CLOG_RESET, ("b", block_num));
            snapshot_pending = true;
            pending_snapshot_path = output.string();
        } else {
            ilog(CLOG_GREEN "Reached snapshot-at-block ${b}, creating snapshot: ${p}" CLOG_RESET, ("b", block_num)("p", output.string()));
            schedule_async_snapshot(output, "at-block");
        }
    }

    // Urgent fresh snapshot: the latest snapshot is stale relative to the
    // DLT block log (snapshot_block < dlt_start_block). Create a new snapshot
    // immediately on the first synced block so downloading nodes can sync.
    if (needs_fresh_snapshot && !is_syncing) {
        needs_fresh_snapshot = false;
        std::string dir = snapshot_dir;
        fc::path output = fc::path(dir) / ("snapshot-block-" + std::to_string(block_num) + ".vizjson");
        if (is_validator_producing_soon()) {
            ilog(CLOG_GREEN "Deferring urgent fresh snapshot at block ${b}: validator scheduled" CLOG_RESET, ("b", block_num));
            snapshot_pending = true;
            pending_snapshot_path = output.string();
        } else {
            ilog(CLOG_GREEN "Creating urgent fresh snapshot (stale snapshot detected at startup): ${p}" CLOG_RESET, ("p", output.string()));
            schedule_async_snapshot(output, "urgent-fresh");
        }
    }

    // Check --snapshot-every-n-blocks: periodic snapshots (only when synced)
    if (snapshot_every_n_blocks > 0 && block_num % snapshot_every_n_blocks == 0 && !is_syncing) {
        std::string dir = snapshot_dir;
        fc::path output = fc::path(dir) / ("snapshot-block-" + std::to_string(block_num) + ".vizjson");
        if (is_validator_producing_soon()) {
            ilog(CLOG_GREEN "Deferring periodic snapshot at block ${b}: validator scheduled to produce next block" CLOG_RESET, ("b", block_num));
            snapshot_pending = true;
            pending_snapshot_path = output.string();
        } else {
            ilog(CLOG_GREEN "Periodic snapshot at block ${b}: ${p}" CLOG_RESET, ("b", block_num)("p", output.string()));
            schedule_async_snapshot(output, "periodic");
        }
    }
}

void snapshot_plugin::plugin_impl::start_stalled_sync_detection() {
    if (stalled_sync_check_running.exchange(true)) {
        return; // Already running
    }
    last_block_received_time = fc::time_point::now();
    // Must run on a dedicated fc::thread — the main thread is blocked in
    // io_serv->run() and never pumps the fc fiber scheduler, so fc::async()
    // fibers scheduled there will never execute.
    if (!stalled_sync_thread) {
        stalled_sync_thread = std::make_unique<fc::thread>("stalled_sync");
    }
    stalled_sync_check_future = stalled_sync_thread->async([this]() {
        check_stalled_sync_loop();
    }, "stalled_sync_check");
    ilog(CLOG_YELLOW "Stalled sync detection started (timeout: ${m} min)" CLOG_RESET, ("m", stalled_sync_timeout_minutes));
}

void snapshot_plugin::plugin_impl::stop_stalled_sync_detection() {
    if (!stalled_sync_check_running.exchange(false)) {
        return; // Not running
    }
    if (stalled_sync_check_future.valid()) {
        stalled_sync_check_future.cancel_and_wait();
    }
    if (stalled_sync_thread) {
        stalled_sync_thread->quit();
        stalled_sync_thread.reset();
    }
    ilog(CLOG_YELLOW "Stalled sync detection stopped" CLOG_RESET);
}

void snapshot_plugin::plugin_impl::check_stalled_sync_loop() {
    while (stalled_sync_check_running.load()) {
        try {
            // Check every 30 seconds
            fc::usleep(fc::seconds(30));

            if (!stalled_sync_check_running.load()) {
                break;
            }

            // === Write-lock deadlock detector ===
            // A wedged writer holds the database write lock forever — e.g. a
            // push_block fork-switch whose chainbase undo() failed and was
            // suppressed (see chainbase ~session()).  Every reader then times
            // out ("Unable to acquire READ lock") and the node spams locks
            // until it is killed by hand.  No in-process recovery can take the
            // lock back (close/reopen needs that very lock), so the only fix is
            // to exit and let runit restart vizd — snapshot recovery runs on
            // startup.  expected_long_write() excludes legitimately long writes
            // (snapshot import, reindex/replay), so this fires only on a true
            // wedge: no healthy push_block holds the lock anywhere near this
            // long.  This thread never touches the lock, so it stays alive to
            // observe and act while every DB-touching thread is starved.
            {
                uint64_t held_ms = db.write_lock_held_ms();
                if (held_ms > WRITE_LOCK_DEADLOCK_MS && !db.expected_long_write()) {
                    // Capture the wedged call site before exiting (e.g.
                    // "database.cpp:1688 _push_block tid=...").
                    const std::string holder = db.write_lock_holder_diag();
                    // Count how many deadlock exits happened recently.  Each
                    // detection ends in _Exit, so an in-process counter would
                    // always read 1; persist timestamps to a marker file so a
                    // flap loop (the restart not fixing the wedge) is visible in
                    // the log across restarts.  Best-effort — never let this
                    // bookkeeping get in the way of the exit.
                    uint32_t restart_count = 1;
                    try {
                        const uint32_t now_s = fc::time_point::now().sec_since_epoch();
                        const std::string marker =
                            (appbase::app().data_dir() / "deadlock_restarts").string();
                        std::vector<uint32_t> recent;
                        {
                            std::ifstream in(marker);
                            uint32_t ts;
                            while (in >> ts) {
                                if (now_s >= ts &&
                                    now_s - ts <= WRITE_LOCK_DEADLOCK_FLAP_WINDOW_SEC)
                                    recent.push_back(ts);
                            }
                        }
                        recent.push_back(now_s);
                        restart_count = static_cast<uint32_t>(recent.size());
                        std::ofstream out(marker, std::ios::trunc);
                        for (uint32_t ts : recent) out << ts << "\n";
                    } catch (...) {}

                    std::cerr << "FATAL: database write lock held for " << held_ms
                              << "ms by [" << holder << "] with no expected long "
                              << "write in progress — deadlocked writer. "
                              << "Deadlock restart #" << restart_count
                              << " within last " << (WRITE_LOCK_DEADLOCK_FLAP_WINDOW_SEC / 60)
                              << " min. Exiting so runit restarts vizd and recovers "
                              << "from snapshot." << std::endl;
                    std::cerr.flush();
                    // Hard exit: a graceful shutdown would re-block on the dead
                    // lock (flush/validator_guard need it) and hang again.
                    std::_Exit(1);
                }
            }

            // If a snapshot is currently in progress, the snapshot's
            // strong read lock prevents block processing from acquiring
            // write locks.  This is an expected temporary stall, not a
            // network failure.  Skip the stall check and reset the timer
            // so we don't trigger a false recovery.
            if (snapshot_in_progress.load(std::memory_order_relaxed)) {
                dlog("Stalled sync check skipped: snapshot creation in progress "
                     "(expected to block P2P for 30-120s)");
                last_block_received_time = fc::time_point::now();
                continue;
            }

            auto now = fc::time_point::now();
            auto elapsed = now - last_block_received_time;
            auto timeout = fc::minutes(stalled_sync_timeout_minutes);

            // Forced recovery (validator's DLT minority-fork escalation): run the download
            // path now and let it override the "healthy node" skips below — emergency gating,
            // "head is advancing", "we are master". Those all assume that waiting produces
            // blocks; a state re-deriving the same fork has nothing to wait for. Measured
            // 31.10.2026: an hour of resync ticks at 250 ms with the head never moving.
            const bool forced = forced_recovery_requested.exchange(false, std::memory_order_acq_rel);
            if (forced) {
                wlog("Forced snapshot recovery requested — skipping the waiting stages and "
                     "downloading a fresh snapshot from trusted peers");
            }

            if (elapsed > timeout || forced) {
                bool emergency = false;
                try {
                    db.with_weak_read_lock([&]() {
                        emergency = db.get_dynamic_global_properties().emergency_consensus_active;
                    });
                } catch (...) {}
                if (emergency && !forced) {
                    uint32_t current_head = 0;
                    try {
                        db.with_weak_read_lock([&]() {
                            current_head = db.head_block_num();
                        });
                    } catch (...) {}

                    // If we ARE the emergency master (hold the emergency-private-key
                    // AND committee is in the schedule), solo block production is
                    // normal — the master IS the chain, other nodes sync from us.
                    // Skip stalled sync recovery entirely.
                    bool we_are_master = false;
                    try {
                        auto* validator_plug = appbase::app().find_plugin<graphene::plugins::validator_plugin::validator_plugin>();
                        if (validator_plug && validator_plug->get_state() == appbase::abstract_plugin::started) {
                            we_are_master = validator_plug->is_emergency_master();
                        }
                    } catch (...) {}

                    if (we_are_master) {
                        dlog("Stalled sync timeout reached but we are the emergency master "
                             "(head #${h}) — solo block production is normal, skipping recovery",
                             ("h", current_head));
                        _last_stalled_check_head = current_head;
                        last_block_received_time = fc::time_point::now();
                        continue;
                    }

                    // We are a FOLLOWER (no emergency key, or committee not in schedule).
                    // Check if we've received any network blocks recently.
                    // Self-produced emergency blocks keep the head advancing,
                    // but if no network blocks arrive, we're on an isolated fork.
                    fc::time_point last_network = last_block_received_time;  // default fallback
                    try {
                        auto* p2p = appbase::app().find_plugin<graphene::plugins::p2p::p2p_plugin>();
                        if (p2p && p2p->get_state() == appbase::abstract_plugin::started) {
                            fc::time_point p2p_network_time = p2p->get_last_network_block_time();
                            if (p2p_network_time != fc::time_point()) {
                                last_network = p2p_network_time;
                            }
                        }
                    } catch (...) {}
                    auto network_elapsed = now - last_network;

                    if (current_head > _last_stalled_check_head && network_elapsed < timeout) {
                        // Head advancing AND receiving network blocks recently —
                        // normal emergency consensus operation, skip recovery.
                        dlog("Stalled sync timeout reached but emergency consensus is active "
                             "and head is advancing (${h} > ${prev}) with recent network blocks "
                             "(${net_s}s ago) — skipping",
                             ("h", current_head)("prev", _last_stalled_check_head)
                             ("net_s", network_elapsed.count() / 1000000));
                        _last_stalled_check_head = current_head;
                        last_block_received_time = fc::time_point::now();
                        continue;
                    } else if (current_head > _last_stalled_check_head && network_elapsed >= timeout) {
                        // Head advancing but NO network blocks for the timeout period —
                        // we're on an isolated fork producing blocks solo. Allow recovery.
                        wlog("Stalled sync timeout: emergency follower head advancing to #${h} but "
                             "no network blocks for ${net_s}s — isolated fork, allowing recovery",
                             ("h", current_head)("net_s", network_elapsed.count() / 1000000));
                        _last_stalled_check_head = current_head;
                        // Fall through to P2P recovery / snapshot download logic
                    } else {
                        // Head is stuck — this is a follower node. Allow recovery.
                        wlog("Stalled sync timeout during emergency consensus but head is stuck "
                             "at #${h} — allowing recovery for follower node",
                             ("h", current_head));
                        _last_stalled_check_head = current_head;
                        // Fall through to existing P2P recovery / snapshot download logic
                    }
                }

                uint32_t head_block = db.head_block_num();

                // Escalation: try lightweight P2P recovery first before heavy snapshot download.
                // First trigger  → reconnect seeds + reset peer flags, delay 1 minute.
                // Second trigger → proceed with snapshot download.
                // If a snapshot is currently in progress and holding a read lock,
                // cancel it first — this is likely the cause of the stall.
                if (snapshot_in_progress.load(std::memory_order_relaxed)) {
                    wlog("Stalled sync detected while snapshot in progress — cancelling snapshot to release locks");
                    cancel_snapshot_requested.store(true, std::memory_order_relaxed);
                    // Wait briefly for snapshot to finish/cancel and release locks
                    for (int i = 0; i < 10 && snapshot_in_progress.load(std::memory_order_relaxed); ++i) {
                        fc::usleep(fc::seconds(1));
                    }
                    if (!snapshot_in_progress.load(std::memory_order_relaxed)) {
                        ilog("Snapshot cancelled successfully, locks should be released");
                        // Reset timer — give P2P a chance to recover now that locks are free
                        last_block_received_time = fc::time_point::now();
                        continue;
                    } else {
                        wlog("Snapshot still in progress after 10s wait, proceeding with recovery anyway");
                    }
                }

                if (!_p2p_recovery_attempted && !forced) {
                    std::cerr << "   WARNING: No blocks received for " << (elapsed.count() / 1000000 / 60)
                              << " minutes (head: " << head_block << "). Trying P2P recovery first...\n";
                    wlog("Stalled sync detected: no blocks for ${e} min, head=${h}. "
                         "Attempting P2P recovery before snapshot download.",
                         ("e", elapsed.count() / 1000000 / 60)("h", head_block));

                    try {
                        auto* p2p_plug = appbase::app().find_plugin<graphene::plugins::p2p::p2p_plugin>();
                        if (p2p_plug != nullptr && p2p_plug->get_state() == appbase::abstract_plugin::started) {
                            p2p_plug->trigger_resync();
                            ilog("P2P recovery: resync triggered + seeds reconnected. "
                                 "Waiting 1 minute before attempting snapshot download.");
                        } else {
                            wlog("P2P plugin not available, skipping P2P recovery");
                        }
                    } catch (const fc::exception& e) {
                        wlog("P2P recovery failed: ${e}", ("e", e.to_detail_string()));
                    }

                    _p2p_recovery_attempted = true;
                    // Give P2P recovery 1 minute to work before next check
                    last_block_received_time = fc::time_point::now() - timeout + fc::minutes(1);
                } else {
                    // P2P recovery already attempted and didn't help — proceed with snapshot
                    _p2p_recovery_attempted = false;  // reset guard for next cycle

                    std::cerr << "   WARNING: No blocks received for " << (elapsed.count() / 1000000 / 60)
                              << " minutes (head: " << head_block << "). P2P recovery didn't help. Checking for newer snapshot...\n";
                    wlog("Stalled sync detected: no blocks for ${e} min, head=${h}. "
                         "P2P recovery didn't help, proceeding with snapshot download.",
                         ("e", elapsed.count() / 1000000 / 60)("h", head_block));
                    // Try to download a newer snapshot
                    graphene::plugins::p2p::p2p_plugin* p2p_plug = nullptr;
                    try {
                        p2p_plug = appbase::app().find_plugin<graphene::plugins::p2p::p2p_plugin>();
                    } catch (...) {}
                    try {
                    std::cerr << "   Querying trusted peers for newer snapshot...\n";
                    auto snapshot_path = download_snapshot_from_peers();

                    if (!snapshot_path.empty() && stalled_sync_check_running.load()) {
                        std::cerr << "   Newer snapshot found. Clearing state and re-importing...\n";
                        ilog(CLOG_YELLOW "Newer snapshot downloaded, reloading..." CLOG_RESET);

                        // Stop the check temporarily during reload
                        stalled_sync_check_running.store(false);

                        // Pause P2P block processing to prevent concurrent database
                        // modifications during snapshot reload.  Without this, blocks
                        // arriving while load_snapshot() parses JSON and clears the DB
                        // cause "Caught unexpected exception in plugin", peer
                        // disconnections, socket corruption, and 100% CPU hang.
                        _snapshot_reloading.store(true, std::memory_order_release);
                        try {
                            if (p2p_plug != nullptr && p2p_plug->get_state() == appbase::abstract_plugin::started) {
                                p2p_plug->pause_block_processing();
                            }
                        } catch (...) {
                            wlog("Failed to pause block processing before snapshot reload");
                        }

                        load_snapshot(fc::path(snapshot_path));
                        db.set_dlt_mode(true);
                        db.initialize_hardforks();

                        // Replay blocks from dlt_block_log that are beyond the
                        // snapshot head.  The dlt_block_log may contain blocks
                        // from the previous session that are newer than the
                        // snapshot.  Replaying them here avoids depending on P2P
                        // sync for blocks we already have locally.
                        uint32_t snapshot_head = db.head_block_num();
                        auto dlt_head = db.get_dlt_block_log().head();
                        if (dlt_head && dlt_head->block_num() > snapshot_head) {
                            ilog(CLOG_YELLOW "Replaying dlt_block_log from block ${from} to ${to}..." CLOG_RESET,
                                 ("from", snapshot_head + 1)("to", dlt_head->block_num()));
                            std::cerr << "   Replaying dlt_block_log blocks "
                                      << (snapshot_head + 1) << ".." << dlt_head->block_num() << "...\n";
                            try {
                                db.reindex_from_dlt(snapshot_head + 1);
                            } catch (const fc::exception& e) {
                                elog("Failed to replay dlt_block_log: ${e}", ("e", e.to_detail_string()));
                                std::cerr << "   dlt_block_log replay failed, will rely on P2P sync.\n";
                            }
                        }

                        last_block_received_time = fc::time_point::now();

                        std::cerr << "   === Snapshot reload complete (block " << db.head_block_num() << ") ===\n";
                        ilog(CLOG_YELLOW "Snapshot reload complete at block ${n}" CLOG_RESET, ("n", db.head_block_num()));

                        // Re-initiate P2P sync from the new head block.
                        // Without this, the P2P layer still has stale sync
                        // state from before the snapshot reload and will
                        // never request new blocks from peers.
                        try {
                            if (p2p_plug != nullptr && p2p_plug->get_state() == appbase::abstract_plugin::started) {
                                p2p_plug->resume_block_processing();
                                p2p_plug->trigger_resync();
                                ilog(CLOG_YELLOW "P2P resync triggered after snapshot reload" CLOG_RESET);
                            } else {
                                wlog("P2P plugin not available, cannot trigger resync after snapshot reload");
                            }
                        } catch (const fc::exception& e) {
                            elog("Failed to trigger P2P resync after snapshot reload: ${e}", ("e", e.to_detail_string()));
                        } catch (...) {
                            elog("Failed to trigger P2P resync after snapshot reload: unknown exception");
                        }
                        _snapshot_reloading.store(false, std::memory_order_release);

                        // Restart the check
                        stalled_sync_check_running.store(true);
                    } else {
                        std::cerr << "   No newer snapshot available from peers. Continuing with P2P sync...\n";
                        ilog(CLOG_YELLOW "No newer snapshot available, continuing P2P sync" CLOG_RESET);
                        // Reset timer to avoid immediate retry
                        last_block_received_time = fc::time_point::now();
                    }
                } catch (const snapshot_rewind_refused& e) {
                    // Not a failure: the downloaded snapshot is not ahead of us. State untouched.
                    std::cerr << "   Snapshot refused (not ahead of our state), keeping it: " << e.what() << "\n";
                    wlog("Stalled-sync snapshot refused, keeping current state: ${e}", ("e", e.what()));
                    _snapshot_reloading.store(false, std::memory_order_release);
                    try {
                        if (p2p_plug != nullptr && p2p_plug->get_state() == appbase::abstract_plugin::started) {
                            p2p_plug->resume_block_processing();
                        }
                    } catch (...) {}
                    stalled_sync_check_running.store(true);
                    last_block_received_time = fc::time_point::now();
                } catch (const snapshot_import_left_partial_state& e) {
                    // The database was cleared and the import did not finish. Resuming block
                    // processing here is exactly what produced the 31.10.2026 minority fork: the
                    // node looks alive, holds half a snapshot, and the split is discovered an hour
                    // later by an alarm that has no way to say why. The previous state is gone
                    // inside this process, so the only correct move is to stop and let the restart
                    // import a snapshot again.
                    std::cerr << "   FATAL: snapshot reload failed after the state was cleared: " << e.what() << "\n";
                    elog(CLOG_RED "Snapshot reload FAILED after the database was cleared: ${e}. "
                         "The state is PARTIAL — NOT resuming block processing. Stopping the node; "
                         "restart it to import a snapshot again." CLOG_RESET, ("e", e.to_detail_string()));
                    _snapshot_reloading.store(false, std::memory_order_release);
                    appbase::app().quit();
                    break;
                } catch (const fc::exception& e) {
                    std::cerr << "   Failed to reload snapshot: " << e.what() << "\n";
                    elog("Failed to reload snapshot: ${e}", ("e", e.to_detail_string()));
                    // Nothing was cleared (header, checksum, chain id, or a refusal): the state is
                    // the one we had. Resuming P2P and clearing the reloading flag is safe HERE
                    // and only here — a partial import takes the branch above instead.
                    // Resume P2P and clear reloading flag on failure
                    _snapshot_reloading.store(false, std::memory_order_release);
                    try {
                        if (p2p_plug != nullptr && p2p_plug->get_state() == appbase::abstract_plugin::started) {
                            p2p_plug->resume_block_processing();
                        }
                    } catch (...) {}
                    // Ensure check stays running even if load_snapshot() failed
                    stalled_sync_check_running.store(true);
                    // Reset timer to avoid immediate retry
                    last_block_received_time = fc::time_point::now();
                } catch (const std::exception& e) {
                    std::cerr << "   Failed to reload snapshot: " << e.what() << "\n";
                    elog("Failed to reload snapshot (std): ${e}", ("e", e.what()));
                    _snapshot_reloading.store(false, std::memory_order_release);
                    try {
                        if (p2p_plug != nullptr && p2p_plug->get_state() == appbase::abstract_plugin::started) {
                            p2p_plug->resume_block_processing();
                        }
                    } catch (...) {}
                    stalled_sync_check_running.store(true);
                    last_block_received_time = fc::time_point::now();
                }
                } // else (P2P recovery already attempted)
            }
        } catch (const fc::canceled_exception&) {
            break;
        } catch (const std::exception& e) {
            elog("Error in stalled sync check: ${e}", ("e", e.what()));
            // Reset timer to avoid immediate retry on unexpected errors
            last_block_received_time = fc::time_point::now();
        }
        // Sleep outside catch — fc::usleep cannot yield while an exception is active.
        // On error, the 30s sleep at loop top provides the retry delay.

    }
}

// ============================================================================
// Wire protocol helpers
// ============================================================================

namespace {

/// Timeout for snapshot peer operations (connect, read, write)
const fc::microseconds SNAPSHOT_PEER_TIMEOUT = fc::seconds(5);

/// Read exactly `len` bytes from a tcp_socket with timeout.
/// Returns true on success, false on timeout.
bool read_exact_with_timeout(fc::tcp_socket& sock, char* buf, size_t len, const fc::microseconds& timeout) {
    size_t total = 0;
    auto deadline = fc::time_point::now() + timeout;
    while (total < len) {
        // Use async operation with timeout
        auto read_future = fc::async([&sock, buf, len, total]() -> size_t {
            return sock.readsome(buf + total, len - total);
        });

        auto remaining = deadline - fc::time_point::now();
        if (remaining <= fc::microseconds(0)) {
            return false; // Timeout
        }

        size_t n;
        try {
            n = read_future.wait(remaining);
        } catch (const fc::timeout_exception&) {
            return false; // Timeout
        } catch (const fc::exception&) {
            // Socket error (closed, reset, etc.) - return false to indicate failure
            return false;
        } catch (const std::exception&) {
            // Standard exception - return false to indicate failure
            return false;
        }

        if (n == 0) {
            // Connection closed while reading - return false instead of throwing
            // so callers can handle it gracefully
            return false;
        }
        total += n;
    }
    return true;
}

/// Write exactly `len` bytes to a tcp_socket.
void write_exact(fc::tcp_socket& sock, const char* buf, size_t len) {
    size_t total = 0;
    while (total < len) {
        size_t n = sock.writesome(buf + total, len - total);
        FC_ASSERT(n > 0, "Connection closed while writing");
        total += n;
    }
}

/// Send a message: [4 bytes payload_size][4 bytes msg_type][payload]
void send_message(fc::tcp_socket& sock, uint32_t msg_type, const std::vector<char>& payload) {
    uint32_t payload_size = static_cast<uint32_t>(payload.size());
    write_exact(sock, reinterpret_cast<const char*>(&payload_size), 4);
    write_exact(sock, reinterpret_cast<const char*>(&msg_type), 4);
    if (!payload.empty()) {
        write_exact(sock, payload.data(), payload.size());
    }
    sock.flush();
}

/// Send a message with no payload (e.g. info_request, not_available).
void send_message_empty(fc::tcp_socket& sock, uint32_t msg_type) {
    std::vector<char> empty;
    send_message(sock, msg_type, empty);
}

/// Convert snapshot_deny_reason to human-readable string.
const char* deny_reason_to_string(uint32_t reason) {
    switch (reason) {
        case deny_untrusted:       return "untrusted IP";
        case deny_max_connections: return "server at max concurrent connections";
        case deny_session_limit:   return "too many active sessions from this IP";
        case deny_rate_limited:    return "rate limit exceeded (too many connections per hour)";
        default:                   return "unknown reason";
    }
}

/// Serialize a struct to vector<char> via fc::raw::pack
template<typename T>
std::vector<char> pack_to_vec(const T& obj) {
    return fc::raw::pack(obj);
}

/// Deserialize a struct from vector<char> via fc::raw::unpack
template<typename T>
T unpack_from_vec(const std::vector<char>& data) {
    return fc::raw::unpack<T>(data);
}

/// Send a snapshot_access_denied message with the given reason, then flush.
/// Best-effort: silently ignores send errors (the socket is about to be closed).
void send_access_denied(fc::tcp_socket& sock, uint32_t reason) {
    try {
        snapshot_access_denied_data denial;
        denial.reason = reason;
        send_message(sock, snapshot_access_denied, pack_to_vec(denial));
    } catch (...) {
        // Best-effort: client may have already disconnected
    }
}

/// Read a message with timeout: returns (success, msg_type, payload).
/// Returns success=false on timeout or error.
std::tuple<bool, uint32_t, std::vector<char>> read_message_with_timeout(
    fc::tcp_socket& sock,
    uint32_t max_payload_size = 64 * 1024 * 1024,
    const fc::microseconds& timeout = SNAPSHOT_PEER_TIMEOUT) {

    uint32_t payload_size = 0;
    uint32_t msg_type = 0;

    // Read header (8 bytes) with timeout
    if (!read_exact_with_timeout(sock, reinterpret_cast<char*>(&payload_size), 4, timeout)) {
        return {false, 0, std::vector<char>()};
    }
    if (!read_exact_with_timeout(sock, reinterpret_cast<char*>(&msg_type), 4, timeout)) {
        return {false, 0, std::vector<char>()};
    }

    if (payload_size > max_payload_size) {
        FC_THROW("Message too large: ${s} bytes (limit ${l})",
            ("s", payload_size)("l", max_payload_size));
    }

    std::vector<char> payload(payload_size);
    if (payload_size > 0) {
        if (!read_exact_with_timeout(sock, payload.data(), payload_size, timeout)) {
            return {false, 0, std::vector<char>()};
        }
    }
    return {true, msg_type, std::move(payload)};
}

// ============================================================================
// Native (non-fiber) TCP client for snapshot download
//
// download_snapshot_from_peers() runs on a dedicated std::thread — a real OS
// thread with a guard-page-backed stack — rather than on an fc fiber. fc's
// fibers (boost.context) use plain heap stacks without a guard page; under MSVC
// the prologue stack-probe and table-based SEH unwinding of large, exception-
// heavy frames fault on such stacks, which made the fiber-based download abort
// before it even entered the function. A real OS stack avoids that entirely.
//
// fc::tcp_socket requires the fc fiber scheduler, so the download path uses this
// thin synchronous boost::asio wrapper instead. It mirrors the small slice of
// the fc::tcp_socket interface the wire-protocol helpers rely on, with per-call
// timeouts driven by io_context::run_for().
// ============================================================================
class asio_tcp_socket {
public:
    asio_tcp_socket() : sock_(io_) {}

    /// Resolve "host:port" and connect with an overall timeout.
    /// Returns true on success, false on timeout or error.
    bool connect_to_endpoint(const std::string& host_port, const fc::microseconds& timeout) {
        auto colon = host_port.rfind(':');
        if (colon == std::string::npos) return false;
        const std::string host = host_port.substr(0, colon);
        const std::string port = host_port.substr(colon + 1);

        boost::system::error_code ec;
        boost::asio::ip::tcp::resolver resolver(io_);
        auto results = resolver.resolve(host, port, ec);
        if (ec) return false;

        boost::system::error_code connect_ec = boost::asio::error::would_block;
        boost::asio::async_connect(sock_, results,
            [&connect_ec](const boost::system::error_code& e,
                          const boost::asio::ip::tcp::endpoint&) { connect_ec = e; });
        pump(timeout);
        if (connect_ec == boost::asio::error::would_block) { cancel_close(); return false; }
        if (connect_ec) { cancel_close(); return false; }
        return true;
    }

    /// Read up to `len` bytes. Returns bytes read; 0 on timeout, error, or a
    /// closed connection (callers treat all three as failure, matching the
    /// fc::tcp_socket helpers).
    size_t readsome(char* buf, size_t len, const fc::microseconds& timeout) {
        boost::system::error_code read_ec = boost::asio::error::would_block;
        size_t got = 0;
        sock_.async_read_some(boost::asio::buffer(buf, len),
            [&read_ec, &got](const boost::system::error_code& e, size_t n) { read_ec = e; got = n; });
        pump(timeout);
        if (read_ec == boost::asio::error::would_block) { cancel_close(); return 0; }
        if (read_ec) return 0;
        return got;
    }

    /// Write up to `len` bytes. Returns bytes written; 0 on timeout or error.
    size_t writesome(const char* buf, size_t len, const fc::microseconds& timeout) {
        boost::system::error_code write_ec = boost::asio::error::would_block;
        size_t put = 0;
        sock_.async_write_some(boost::asio::buffer(buf, len),
            [&write_ec, &put](const boost::system::error_code& e, size_t n) { write_ec = e; put = n; });
        pump(timeout);
        if (write_ec == boost::asio::error::would_block) { cancel_close(); return 0; }
        if (write_ec) return 0;
        return put;
    }

    void flush() {}  // async_write_some already pushed the bytes to the socket

    void close() {
        boost::system::error_code ec;
        sock_.close(ec);
    }

    bool is_open() const { return sock_.is_open(); }

private:
    /// Run the io_context until the single outstanding async op completes or the
    /// timeout elapses. The caller's error_code sentinel (initialized to
    /// would_block) tells the two apart.
    void pump(const fc::microseconds& timeout) {
        io_.restart();
        io_.run_for(std::chrono::microseconds(timeout.count()));
    }
    void cancel_close() {
        boost::system::error_code ec;
        sock_.cancel(ec);
        sock_.close(ec);
        // Flush the just-cancelled handler now, while the caller's completion
        // refs are still in scope. Otherwise it would linger in the io_context
        // and fire during a later pump(), writing to dangling stack references.
        io_.restart();
        io_.run();
    }

    boost::asio::io_context io_;
    boost::asio::ip::tcp::socket sock_;
};

/// Read exactly `len` bytes with an overall timeout. See fc::tcp_socket overload.
bool read_exact_with_timeout(asio_tcp_socket& sock, char* buf, size_t len, const fc::microseconds& timeout) {
    size_t total = 0;
    auto deadline = fc::time_point::now() + timeout;
    while (total < len) {
        auto remaining = deadline - fc::time_point::now();
        if (remaining <= fc::microseconds(0)) return false;
        size_t n = sock.readsome(buf + total, len - total, remaining);
        if (n == 0) return false;  // timeout or connection closed
        total += n;
    }
    return true;
}

void write_exact(asio_tcp_socket& sock, const char* buf, size_t len) {
    size_t total = 0;
    while (total < len) {
        size_t n = sock.writesome(buf + total, len - total, SNAPSHOT_PEER_TIMEOUT);
        FC_ASSERT(n > 0, "Connection closed while writing");
        total += n;
    }
}

void send_message(asio_tcp_socket& sock, uint32_t msg_type, const std::vector<char>& payload) {
    uint32_t payload_size = static_cast<uint32_t>(payload.size());
    write_exact(sock, reinterpret_cast<const char*>(&payload_size), 4);
    write_exact(sock, reinterpret_cast<const char*>(&msg_type), 4);
    if (!payload.empty()) {
        write_exact(sock, payload.data(), payload.size());
    }
    sock.flush();
}

void send_message_empty(asio_tcp_socket& sock, uint32_t msg_type) {
    std::vector<char> empty;
    send_message(sock, msg_type, empty);
}

std::tuple<bool, uint32_t, std::vector<char>> read_message_with_timeout(
    asio_tcp_socket& sock,
    uint32_t max_payload_size,
    const fc::microseconds& timeout) {

    uint32_t payload_size = 0;
    uint32_t msg_type = 0;

    if (!read_exact_with_timeout(sock, reinterpret_cast<char*>(&payload_size), 4, timeout)) {
        return {false, 0, std::vector<char>()};
    }
    if (!read_exact_with_timeout(sock, reinterpret_cast<char*>(&msg_type), 4, timeout)) {
        return {false, 0, std::vector<char>()};
    }

    if (payload_size > max_payload_size) {
        FC_THROW("Message too large: ${s} bytes (limit ${l})",
            ("s", payload_size)("l", max_payload_size));
    }

    std::vector<char> payload(payload_size);
    if (payload_size > 0) {
        if (!read_exact_with_timeout(sock, payload.data(), payload_size, timeout)) {
            return {false, 0, std::vector<char>()};
        }
    }
    return {true, msg_type, std::move(payload)};
}

} // anonymous namespace

// ============================================================================
// Snapshot file discovery
// ============================================================================

fc::path snapshot_plugin::plugin_impl::find_latest_snapshot() {
    std::string dir = snapshot_dir;
    fc::path dir_path(dir);

    if (!fc::exists(dir_path) || !fc::is_directory(dir_path)) {
        return fc::path();
    }

    fc::path best_path;
    uint32_t best_block = 0;

    boost::filesystem::directory_iterator end_itr;
    for (boost::filesystem::directory_iterator itr(dir); itr != end_itr; ++itr) {
        if (boost::filesystem::is_regular_file(itr->status())) {
            std::string filename = itr->path().filename().string();
            std::string ext = itr->path().extension().string();
            // Accept .vizjson and .json snapshot files
            if (ext == ".vizjson" || ext == ".json") {
                // Try to parse block number from filename: snapshot-block-NNNNN.ext
                auto pos = filename.find("snapshot-block-");
                if (pos != std::string::npos) {
                    try {
                        std::string num_str = filename.substr(pos + 15);
                        // Remove extension
                        auto dot_pos = num_str.find('.');
                        if (dot_pos != std::string::npos) {
                            num_str = num_str.substr(0, dot_pos);
                        }
                        uint32_t block_num = static_cast<uint32_t>(std::stoul(num_str));
                        if (block_num > best_block) {
                            best_block = block_num;
                            best_path = fc::path(itr->path().string());
                        }
                    } catch (...) {
                        // Skip files with unparseable names
                    }
                }
            }
        }
    }

    return best_path;
}

void snapshot_plugin::plugin_impl::cleanup_old_snapshots() {
    if (snapshot_max_age_days == 0) return;

    std::string dir = snapshot_dir;
    if (!fc::exists(fc::path(dir)) || !fc::is_directory(fc::path(dir))) return;

    auto now = std::time(nullptr);
    uint64_t max_age_sec = static_cast<uint64_t>(snapshot_max_age_days) * 86400;
    uint32_t removed = 0;

    try {
        boost::filesystem::directory_iterator end_itr;
        for (boost::filesystem::directory_iterator itr(dir); itr != end_itr; ++itr) {
            if (!boost::filesystem::is_regular_file(itr->status())) continue;

            std::string filename = itr->path().filename().string();
            std::string ext = itr->path().extension().string();

            if (ext != ".vizjson" && ext != ".json") continue;
            if (filename.find("snapshot-block-") == std::string::npos) continue;

            auto mtime = boost::filesystem::last_write_time(itr->path());
            uint64_t age_sec = static_cast<uint64_t>(now - mtime);
            if (age_sec > max_age_sec) {
                ilog(CLOG_GREEN "Removing old snapshot (${days}d old): ${f}" CLOG_RESET,
                     ("days", age_sec / 86400)("f", filename));
                boost::filesystem::remove(itr->path());
                ++removed;
            }
        }
    } catch (const std::exception& e) {
        wlog("Error during snapshot cleanup: ${e}", ("e", e.what()));
    }

    if (removed > 0) {
        ilog(CLOG_GREEN "Snapshot cleanup: removed ${n} old snapshot(s)" CLOG_RESET, ("n", removed));
    }
}

// ============================================================================
// Snapshot TCP server
// ============================================================================

void snapshot_plugin::plugin_impl::start_server() {
    if (!allow_snapshot_serving) return;

    auto ep = fc::ip::endpoint::from_string(snapshot_serve_endpoint_str);

    // Create a dedicated fc::thread for server fibers.
    // The main thread never runs the fc fiber scheduler (it's in io_serv->run()),
    // so fibers scheduled via fc::async() on the main thread would never execute.
    server_thread = std::make_unique<fc::thread>("snapshot_server");

    tcp_srv = std::make_unique<fc::tcp_server>();
    tcp_srv->set_reuse_address();
    tcp_srv->listen(ep);
    server_running = true;
    last_accept_activity.store(fc::time_point::now());

    ilog(CLOG_YELLOW "Snapshot TCP server listening on ${ep}" CLOG_RESET, ("ep", snapshot_serve_endpoint_str));

    accept_loop_future = server_thread->async([this]() {
        accept_loop();
    }, "snapshot_accept_loop");

    // Start watchdog to detect and restart dead accept loops
    watchdog_running.store(true);
    watchdog_future = server_thread->async([this, ep]() {
        while (watchdog_running.load() && server_running) {
            fc::usleep(fc::seconds(WATCHDOG_CHECK_INTERVAL_SEC));
            if (!watchdog_running.load() || !server_running) break;

            auto last = last_accept_activity.load();
            auto now = fc::time_point::now();
            auto idle_sec = static_cast<int64_t>((now - last).count() / 1000000);

            // Check if accept loop future has completed (loop died)
            if (accept_loop_future.valid() && accept_loop_future.ready()) {
                elog(CLOG_RED "Snapshot server: accept loop has DIED! Idle ${s} sec. Restarting..." CLOG_RESET,
                     ("s", idle_sec));

                // Clean up old state before restarting
                try { accept_loop_future.wait(); } catch (...) {}

                if (!server_running) break;

                // Restart accept loop on a fresh server socket
                try {
                    if (tcp_srv) tcp_srv->close();
                } catch (...) {}

                tcp_srv = std::make_unique<fc::tcp_server>();
                tcp_srv->set_reuse_address();
                tcp_srv->listen(ep);

                // Reset all anti-spam state to clear any corruption
                {
                    fc::scoped_lock<fc::mutex> lock(sessions_mutex);
                    active_sessions.clear();
                    connection_history.clear();
                }
                active_connection_count.store(0);

                ilog(CLOG_YELLOW "Snapshot server: accept loop restarted on ${ep}" CLOG_RESET,
                     ("ep", snapshot_serve_endpoint_str));

                accept_loop_future = server_thread->async([this]() {
                    accept_loop();
                }, "snapshot_accept_loop");

                last_accept_activity.store(fc::time_point::now());
            }
        }
    }, "snapshot_watchdog");
}

void snapshot_plugin::plugin_impl::stop_server() {
    server_running = false;
    watchdog_running.store(false);
    if (watchdog_future.valid() && !watchdog_future.ready()) {
        watchdog_future.cancel("shutdown");
        try { watchdog_future.wait(); } catch (...) {}
    }
    if (tcp_srv) {
        tcp_srv->close();
    }
    if (accept_loop_future.valid() && !accept_loop_future.ready()) {
        accept_loop_future.cancel("shutdown");
        try { accept_loop_future.wait(); } catch (...) {}
    }
    // Shut down the dedicated server thread after all fibers are canceled.
    // This ensures no fibers are still running when the thread exits.
    if (server_thread) {
        try { server_thread->quit(); } catch (...) {}
        server_thread.reset();
    }
}

void snapshot_plugin::plugin_impl::accept_loop() {
    ilog(CLOG_YELLOW "Snapshot server: accept loop started" CLOG_RESET);
    int accept_count = 0;

    while (server_running) {
        try {
            auto sock_ptr = std::make_shared<fc::tcp_socket>();
            tcp_srv->accept(*sock_ptr);

            if (!server_running) break;

            // Update watchdog activity timestamp
            last_accept_activity.store(fc::time_point::now());
            accept_count++;

            // Client may disconnect immediately after accept completes, causing
            // remote_endpoint() to throw "Transport endpoint is not connected".
            // Handle this gracefully — just skip the connection.
            fc::ip::endpoint remote;
            try {
                remote = sock_ptr->remote_endpoint();
            } catch (...) {
                try { sock_ptr->close(); } catch (...) {}
                continue;
            }
            uint32_t remote_ip = static_cast<uint32_t>(remote.get_address());

            // Trust enforcement (always active, even with anti-spam disabled)
            if (allow_snapshot_serving_only_trusted) {
                if (trusted_ips.find(remote_ip) == trusted_ips.end()) {
                    wlog("Snapshot server: rejected untrusted connection from ${ip} "
                         "(not in snapshot-serve-allow-ip list, ${n} IPs allowed)",
                         ("ip", std::string(remote.get_address()))("n", trusted_ips.size()));
                    send_access_denied(*sock_ptr, deny_untrusted);
                    try { sock_ptr->close(); } catch (...) {}
                    continue;
                }
            }

            // Anti-spam checks — skip entirely if disabled via config
            if (!disable_snapshot_anti_spam) {
                // Reject if max concurrent connections reached
                if (active_connection_count.load() >= MAX_CONCURRENT_CONNECTIONS) {
                    wlog("Snapshot server: max concurrent connections reached, rejecting ${ip}",
                         ("ip", std::string(remote.get_address())));
                    send_access_denied(*sock_ptr, deny_max_connections);
                    try { sock_ptr->close(); } catch (...) {}
                    continue;
                }

                // Anti-spam checks: determine rejection reason under mutex, then
                // send denial and close socket OUTSIDE the mutex to avoid blocking
                // I/O while holding the lock (which could stall the accept loop).
                uint32_t deny_reason = 0;  // 0 = accepted, non-zero = rejection reason

                {
                    fc::scoped_lock<fc::mutex> lock(sessions_mutex);

                    // Periodic cleanup: prune stale connection_history entries for ALL IPs.
                    // Without this, entries for IPs that never reconnect accumulate forever,
                    // causing unbounded memory growth over days of operation.
                    {
                        auto now = fc::time_point::now();
                        auto cutoff = now - fc::seconds(RATE_LIMIT_WINDOW_SEC);
                        for (auto it = connection_history.begin(); it != connection_history.end(); ) {
                            auto& hist = it->second;
                            hist.erase(
                                std::remove_if(hist.begin(), hist.end(),
                                    [&cutoff](const fc::time_point& t) { return t < cutoff; }),
                                hist.end());
                            if (hist.empty()) {
                                it = connection_history.erase(it);
                            } else {
                                ++it;
                            }
                        }
                    }

                    // Anti-spam: reject if this IP already has MAX_SESSIONS_PER_IP active sessions
                    auto sess_it = active_sessions.find(remote_ip);
                    if (sess_it != active_sessions.end() && sess_it->second >= MAX_SESSIONS_PER_IP) {
                        wlog("Snapshot server: rejected connection from ${ip} (${n} active sessions, limit ${l})",
                             ("ip", std::string(remote.get_address()))
                             ("n", sess_it->second)("l", MAX_SESSIONS_PER_IP));
                        deny_reason = deny_session_limit;
                    }

                    // Anti-spam: rate limiting (max MAX_CONNECTIONS_PER_HOUR connections per hour per IP)
                    if (deny_reason == 0) {
                        auto now = fc::time_point::now();
                        auto cutoff = now - fc::seconds(RATE_LIMIT_WINDOW_SEC);
                        auto& history = connection_history[remote_ip];

                        // Prune old entries outside the window
                        history.erase(
                            std::remove_if(history.begin(), history.end(),
                                [&cutoff](const fc::time_point& t) { return t < cutoff; }),
                            history.end());

                        if (history.empty()) {
                            connection_history.erase(remote_ip);
                            // Fresh entry after pruning — always allow
                            connection_history[remote_ip].push_back(now);
                        } else if (history.size() >= MAX_CONNECTIONS_PER_HOUR) {
                            wlog("Snapshot server: rate limit exceeded for ${ip} (${n} connections in last hour)",
                                 ("ip", std::string(remote.get_address()))("n", history.size()));
                            deny_reason = deny_rate_limited;
                        } else {
                            history.push_back(now);
                        }
                    }

                    // Register active session only if accepted
                    if (deny_reason == 0) {
                        active_sessions[remote_ip]++;
                    }
                }

                // Handle rejection OUTSIDE the mutex (no blocking I/O under lock)
                if (deny_reason != 0) {
                    send_access_denied(*sock_ptr, deny_reason);
                    try { sock_ptr->close(); } catch (...) {}
                    continue;
                }
            } else {
                // Anti-spam disabled — always accept, just register session
                fc::scoped_lock<fc::mutex> lock(sessions_mutex);
                active_sessions[remote_ip]++;
            }

            active_connection_count.fetch_add(1);

            ilog(CLOG_YELLOW "Snapshot server: accepted connection from ${ip}:${port} (total ${n})" CLOG_RESET,
                 ("ip", std::string(remote.get_address()))("port", remote.port())("n", accept_count));

            // Handle connection asynchronously in a separate fiber.
            // The socket is heap-allocated (shared_ptr) so it survives the accept_loop
            // iteration and lives until the async fiber completes.
            auto deadline = fc::time_point::now() + fc::seconds(CONNECTION_TIMEOUT_SEC);
            try {
                server_thread->async([this, sock_ptr, remote_ip, deadline]() {
                    try {
                        handle_connection(*sock_ptr, deadline, remote_ip);
                    } catch (const fc::exception& e) {
                        wlog("Snapshot server: error handling connection: ${e}", ("e", e.to_detail_string()));
                    } catch (const std::exception& e) {
                        wlog("Snapshot server: error handling connection: ${e}", ("e", e.what()));
                    } catch (...) {
                        wlog("Snapshot server: unknown error handling connection");
                    }

                    // Session cleanup is handled by handle_connection's RAII guard.
                    // Only clean up connection count and socket here.
                    active_connection_count.fetch_sub(1);
                    try { sock_ptr->close(); } catch (...) {}
                }, "snapshot_handle_connection");
            } catch (...) {
                // fc::async failed (e.g. resource exhaustion) — clean up to prevent
                // active_connection_count and active_sessions from leaking permanently.
                // Without this, repeated failures would eventually saturate
                // MAX_CONCURRENT_CONNECTIONS and block ALL new connections.
                wlog("Snapshot server: failed to spawn connection handler, cleaning up");
                active_connection_count.fetch_sub(1);
                {
                    fc::scoped_lock<fc::mutex> lock(sessions_mutex);
                    auto it = active_sessions.find(remote_ip);
                    if (it != active_sessions.end()) {
                        if (it->second > 1) {
                            it->second--;
                        } else {
                            active_sessions.erase(it);
                        }
                    }
                }
                try { sock_ptr->close(); } catch (...) {}
            }

        } catch (const fc::canceled_exception&) {
            break;
        } catch (const fc::exception& e) {
            if (server_running) {
                elog("Snapshot server: accept error: ${e}", ("e", e.to_detail_string()));
                fc::usleep(fc::seconds(1));
            }
        } catch (const std::exception& e) {
            // CRITICAL: Without this catch, any std::exception (e.g. std::bad_alloc
            // from map/vector operations) would kill the accept loop permanently.
            // After the loop dies, tcp_srv is still listening but nobody calls
            // accept() — clients get connection timeouts with no error in the log.
            if (server_running) {
                elog("Snapshot server: accept error (std::exception): ${e}", ("e", e.what()));
                fc::usleep(fc::seconds(1));
            }
        } catch (...) {
            if (server_running) {
                elog("Snapshot server: unknown accept error");
                fc::usleep(fc::seconds(1));
            }
        }
    }

    ilog("Snapshot server: accept loop exiting after ${n} connections", ("n", accept_count));
}

void snapshot_plugin::plugin_impl::handle_connection(fc::tcp_socket& sock, fc::time_point deadline, uint32_t remote_ip) {
    auto remote = sock.remote_endpoint();
    std::string remote_str = std::string(remote.get_address()) + ":" + std::to_string(remote.port());

    // RAII guard: eagerly decrement active session count when this function exits.
    // This prevents race conditions where a client reconnects before the async
    // fiber wrapper has a chance to clean up the session.
    struct session_guard {
        snapshot_plugin::plugin_impl& self;
        uint32_t ip;
        bool released = false;
        session_guard(snapshot_plugin::plugin_impl& s, uint32_t i) : self(s), ip(i) {}
        ~session_guard() { release(); }
        void release() {
            if (!released) {
                released = true;
                fc::scoped_lock<fc::mutex> lock(self.sessions_mutex);
                auto it = self.active_sessions.find(ip);
                if (it != self.active_sessions.end()) {
                    if (it->second > 1) {
                        it->second--;
                    } else {
                        self.active_sessions.erase(it);
                    }
                }
            }
        }
    } guard(*this, remote_ip);

    ilog(CLOG_YELLOW "Snapshot server: handling connection from ${remote}" CLOG_RESET, ("remote", remote_str));

    // Update watchdog activity (connection is being processed)
    last_accept_activity.store(fc::time_point::now());

    // Check deadline before initial read
    if (fc::time_point::now() > deadline) {
        wlog("Snapshot server: connection timeout before processing request from ${remote}", ("remote", remote_str));
        return;
    }

    // Read initial request (server-side: small payload limit) with timeout.
    // Use 256 KB to tolerate slightly oversized messages from future protocol versions,
    // while still rejecting non-protocol traffic (P2P nodes, scanners, browsers).
    auto msg_result = read_message_with_timeout(sock, 256 * 1024, fc::seconds(10));
    if (!std::get<0>(msg_result)) {
        wlog("Snapshot server: timeout reading request from ${remote}", ("remote", remote_str));
        return;
    }
    uint32_t msg_type = std::get<1>(msg_result);

    ilog(CLOG_YELLOW "Snapshot server: received message type ${type} from ${remote}" CLOG_RESET,
         ("type", msg_type)("remote", remote_str));

    if (msg_type == snapshot_info_request) {
        // Use cached snapshot info if available, otherwise find and cache
        if (cached_snap_path.empty() || !fc::exists(fc::path(cached_snap_path))) {
            fc::path snap_path = find_latest_snapshot();
            if (snap_path.string().empty() || !fc::exists(snap_path)) {
                ilog(CLOG_YELLOW "Snapshot server: no snapshot available, sending NOT_AVAILABLE to ${remote}" CLOG_RESET,
                     ("remote", remote_str));
                try {
                    send_message_empty(sock, snapshot_not_available);
                    ilog(CLOG_YELLOW "Snapshot server: sent snapshot_not_available to ${remote}" CLOG_RESET, ("remote", remote_str));
                } catch (const fc::exception& e) {
                    wlog("Snapshot server: error sending NOT_AVAILABLE to ${remote}: ${e}",
                         ("remote", remote_str)("e", e.to_detail_string()));
                } catch (const std::exception& e) {
                    wlog("Snapshot server: error sending NOT_AVAILABLE to ${remote}: ${e}",
                         ("remote", remote_str)("e", e.what()));
                }
                return;
            }
            update_snapshot_cache(snap_path);
        }

        if (cached_snap_size == 0) {
            ilog(CLOG_YELLOW "Snapshot server: snapshot has zero size, sending NOT_AVAILABLE to ${remote}" CLOG_RESET,
                 ("remote", remote_str));
            try {
                send_message_empty(sock, snapshot_not_available);
            } catch (const fc::exception& e) {
                wlog("Snapshot server: error sending NOT_AVAILABLE to ${remote}: ${e}",
                     ("remote", remote_str)("e", e.to_detail_string()));
            } catch (const std::exception& e) {
                wlog("Snapshot server: error sending NOT_AVAILABLE to ${remote}: ${e}",
                     ("remote", remote_str)("e", e.what()));
            }
            return;
        }

        // AGE IS NOT A DEFECT: a snapshot is by construction older than our own LIB. We take it at
        // head, and LIB only reaches that block `history-count-blocks` later, so in steady state
        // every snapshot on disk is below LIB — measured 01.11.2026: stand 120 vs LIB 125, mainnet
        // 84 823 200 vs LIB 84 826 982 (~3 780 blocks). The previous check refused to serve in
        // exactly that state, so a fresh node asking a healthy peer got NOT_AVAILABLE and fell back
        // to syncing from genesis (log: "newest snapshot at block ... is below our own LIB ...;
        // refusing to serve it"), i.e. snapshot bootstrap was dead for all but the seconds between
        // a snapshot being written and LIB catching up.
        //
        // The harm the check was written against — a peer that already has a higher state adopting
        // an older snapshot and rewinding — is caught on the CLIENT side, where the floor is known:
        // the pre-download check refuses a snapshot below our own floor, and load_snapshot() asserts
        // the same with --allow-snapshot-rewind as the only way through. A fresh peer with no state
        // to lose starts from an older block and simply syncs forward, which is still better than
        // genesis. So the server keeps the FACT (it is worth seeing in the log when an old node
        // serves an old file) and drops the REFUSAL.
        uint32_t serve_floor = 0;
        try {
            db.with_weak_read_lock([&]() {
                serve_floor = db.get_dynamic_global_properties().last_irreversible_block_num;
            });
        } catch (const fc::exception &e) {
            wlog("Snapshot server: cannot read own LIB: ${e}", ("e", e.to_detail_string()));
        } catch (const std::exception &e) {
            wlog("Snapshot server: cannot read own LIB: ${e}", ("e", e.what()));
        }
        if (serve_floor > 0 && cached_snap_block_num < serve_floor) {
            wlog(CLOG_YELLOW "Snapshot server: snapshot at block ${b} is below our own LIB ${l} "
                 "(normal: LIB advances after the file was written); serving it to ${remote}",
                 ("b", cached_snap_block_num)("l", serve_floor)("remote", remote_str));
        }

        snapshot_info_reply_data reply;
        reply.block_num = cached_snap_block_num;
        reply.checksum = cached_snap_checksum;
        reply.compressed_size = cached_snap_size;

        ilog(CLOG_YELLOW "Snapshot server: offering snapshot at block ${b}, size ${s} bytes to ${remote}" CLOG_RESET,
             ("b", cached_snap_block_num)("s", cached_snap_size)("remote", remote_str));

        try {
            send_message(sock, snapshot_info_reply, pack_to_vec(reply));
            ilog(CLOG_YELLOW "Snapshot server: sent snapshot_info_reply to ${remote}" CLOG_RESET, ("remote", remote_str));
        } catch (const fc::exception& e) {
            wlog("Snapshot server: error sending snapshot_info_reply to ${remote}: ${e}",
                 ("remote", remote_str)("e", e.to_detail_string()));
            return;
        } catch (const std::exception& e) {
            wlog("Snapshot server: error sending snapshot_info_reply to ${remote}: ${e}",
                 ("remote", remote_str)("e", e.what()));
            return;
        }

        std::string serve_path = cached_snap_path;
        uint64_t file_size = cached_snap_size;

        // Now wait for data requests in a loop.
        // The client may close after receiving just the info (Phase 1 query).
        // This is normal — treat EOF here as a clean disconnect.
        auto serve_start = fc::time_point::now();
        uint64_t bytes_sent = 0;
        while (true) {
            try {
                // Check connection deadline before each chunk operation
                if (fc::time_point::now() > deadline) {
                    wlog("Snapshot server: connection timeout during transfer to ${remote} "
                         "(sent ${b}/${t} bytes)",
                         ("remote", remote_str)("b", bytes_sent)("t", file_size));
                    return;
                }

                // Use longer per-chunk timeout for data requests to support slow clients.
                // Client has 5 min to request next chunk (includes their processing time).
                // But overall connection is bounded by the deadline above.
                auto req_result = read_message_with_timeout(sock, 256 * 1024, fc::minutes(5));
                if (!std::get<0>(req_result)) {
                    wlog("Snapshot server: timeout waiting for data request from ${remote}", ("remote", remote_str));
                    return;
                }
                if (std::get<1>(req_result) != snapshot_data_request) break;

                auto req = unpack_from_vec<snapshot_data_request_data>(std::get<2>(req_result));

                // Read chunk from file
                std::ifstream chunk_in(serve_path, std::ios::binary);
                FC_ASSERT(chunk_in.is_open(), "Failed to open snapshot for serving");

                const uint32_t to_read = detail::snapshot_chunk_length(req.offset, req.chunk_size, file_size);
                chunk_in.seekg(req.offset, std::ios::beg);

                snapshot_data_reply_data reply_data;
                reply_data.offset = req.offset;
                reply_data.data.resize(to_read);
                if (to_read > 0) {
                    chunk_in.read(reply_data.data.data(), to_read);
                }
                reply_data.is_last = (req.offset + to_read >= file_size);
                chunk_in.close();

                send_message(sock, snapshot_data_reply, pack_to_vec(reply_data));
                bytes_sent += to_read;

                if (reply_data.is_last) break;
            } catch (const fc::eof_exception&) {
                // Client disconnected — normal for info-only queries (Phase 1)
                if (bytes_sent == 0) {
                    ilog(CLOG_YELLOW "Snapshot server: client disconnected after info query (normal)" CLOG_RESET);
                } else {
                    wlog("Snapshot server: client disconnected during transfer at ${b}/${t} bytes",
                         ("b", bytes_sent)("t", file_size));
                }
                return;
            } catch (const fc::exception& e) {
                // Handle other socket errors (broken pipe, connection reset, etc.)
                wlog("Snapshot server: socket error during transfer to ${remote}: ${e}",
                     ("remote", remote_str)("e", e.to_detail_string()));
                return;
            } catch (const std::exception& e) {
                // Handle standard exceptions
                wlog("Snapshot server: standard exception during transfer to ${remote}: ${e}",
                     ("remote", remote_str)("e", e.what()));
                return;
            }
        }

        auto serve_elapsed = double((fc::time_point::now() - serve_start).count()) / 1000000.0;
        ilog(CLOG_YELLOW "Snapshot server: served ${s} bytes in ${t} sec" CLOG_RESET, ("s", bytes_sent)("t", serve_elapsed));
    }
}

// ============================================================================
// Snapshot TCP client
// ============================================================================

std::string snapshot_plugin::plugin_impl::download_snapshot_from_peers() {
    FC_ASSERT(!trusted_snapshot_peers.empty(), "No trusted snapshot peers configured");

    std::cerr << "   Querying " << trusted_snapshot_peers.size() << " trusted peer(s) for snapshot info...\n";

    // Never import state this node already considers final. load_snapshot() makes the
    // snapshot head irreversible (LIB = snapshot head), so a snapshot below our LIB silently
    // takes back blocks we have already committed: from then on every block above it is
    // refused with undo_database_exception, and the validator schedule is computed from a
    // head no one else is on (mainnet 31.10.2026 — the stalled-sync recovery rewound four
    // nodes to block 84792000 while their LIB was 84792899).
    // The floor is max(head, LIB) on purpose: after such a reload head < LIB, so reading
    // head alone would let the next check repeat the same mistake.
    const uint32_t own_floor = detail::read_own_snapshot_floor(db);

    // Phase 1: Query all peers for snapshot info
    struct peer_info {
        std::string endpoint_str;
        uint32_t block_num = 0;
        fc::sha256 checksum;
        uint64_t compressed_size = 0;
    };
    std::vector<peer_info> available_peers;
    size_t skipped_below_floor = 0;

    for (const auto& peer_str : trusted_snapshot_peers) {
        try {
            std::cerr << "   Connecting to peer " << peer_str << "...\n";
            ilog(CLOG_YELLOW "Querying snapshot info from peer ${p}..." CLOG_RESET, ("p", peer_str));
            asio_tcp_socket sock;

            // Connect with timeout
            if (!sock.connect_to_endpoint(peer_str, SNAPSHOT_PEER_TIMEOUT)) {
                std::cerr << "   Peer " << peer_str << ": connection timeout\n";
                wlog("Connection timeout to peer ${p}", ("p", peer_str));
                sock.close();
                continue;
            }

            try {
                send_message_empty(sock, snapshot_info_request);
            } catch (const fc::exception& e) {
                // Send failed — server may have rejected us with an access-denied message.
                // Try a brief read to see if the server sent a denial before closing.
                auto rej_result = read_message_with_timeout(sock, 256 * 1024, fc::seconds(5));
                if (std::get<0>(rej_result) && std::get<1>(rej_result) == snapshot_access_denied) {
                    auto denial = unpack_from_vec<snapshot_access_denied_data>(std::get<2>(rej_result));
                    std::cerr << "   Peer " << peer_str << ": access denied (" << deny_reason_to_string(denial.reason) << ")\n";
                    wlog("Peer ${p} denied access: ${r}", ("p", peer_str)("r", deny_reason_to_string(denial.reason)));
                } else {
                    std::cerr << "   Peer " << peer_str << ": send failed\n";
                    wlog("Failed to send info request to peer ${p}: ${e}", ("p", peer_str)("e", e.to_detail_string()));
                }
                sock.close();
                continue;
            } catch (const std::exception& e) {
                // Send failed — try reading denial message
                auto rej_result = read_message_with_timeout(sock, 256 * 1024, fc::seconds(5));
                if (std::get<0>(rej_result) && std::get<1>(rej_result) == snapshot_access_denied) {
                    auto denial = unpack_from_vec<snapshot_access_denied_data>(std::get<2>(rej_result));
                    std::cerr << "   Peer " << peer_str << ": access denied (" << deny_reason_to_string(denial.reason) << ")\n";
                    wlog("Peer ${p} denied access: ${r}", ("p", peer_str)("r", deny_reason_to_string(denial.reason)));
                } else {
                    std::cerr << "   Peer " << peer_str << ": send failed\n";
                    wlog("Failed to send info request to peer ${p}: ${e}", ("p", peer_str)("e", e.what()));
                }
                sock.close();
                continue;
            }

            // Read response with timeout
            auto resp_result = read_message_with_timeout(sock, 256 * 1024, SNAPSHOT_PEER_TIMEOUT);
            if (!std::get<0>(resp_result)) {
                std::cerr << "   Peer " << peer_str << ": response timeout\n";
                wlog("Response timeout from peer ${p}", ("p", peer_str));
                sock.close();
                continue;
            }

            uint32_t resp_msg_type = std::get<1>(resp_result);
            const auto& resp_payload = std::get<2>(resp_result);

            if (resp_msg_type == snapshot_info_reply) {
                auto info = unpack_from_vec<snapshot_info_reply_data>(resp_payload);
                std::cerr << "   Peer " << peer_str << ": snapshot at block "
                          << info.block_num << " (" << (info.compressed_size / 1048576) << " MB)\n";
                ilog(CLOG_YELLOW "Peer ${p}: snapshot at block ${b}, size ${s} bytes" CLOG_RESET,
                     ("p", peer_str)("b", info.block_num)("s", info.compressed_size));
                if (!snapshot_ahead_of_floor(own_floor, info.block_num)) {
                    // Importing it would roll our finality backwards; there is nothing to gain.
                    std::cerr << "   Peer " << peer_str << ": snapshot at block " << info.block_num
                              << " is not ahead of our own head/LIB " << own_floor << " — ignoring\n";
                    wlog(CLOG_RED "Peer ${p}: snapshot at block ${b} is not ahead of our own head/LIB ${f}; "
                         "refusing to import state below our finality" CLOG_RESET,
                         ("p", peer_str)("b", info.block_num)("f", own_floor));
                    ++skipped_below_floor;
                } else {
                    available_peers.push_back({peer_str, info.block_num, info.checksum, info.compressed_size});
                }
            } else if (resp_msg_type == snapshot_not_available) {
                std::cerr << "   Peer " << peer_str << ": no snapshot available\n";
                ilog(CLOG_YELLOW "Peer ${p}: no snapshot available" CLOG_RESET, ("p", peer_str));
            } else if (resp_msg_type == snapshot_access_denied) {
                auto denial = unpack_from_vec<snapshot_access_denied_data>(resp_payload);
                std::cerr << "   Peer " << peer_str << ": access denied (" << deny_reason_to_string(denial.reason) << ")\n";
                wlog("Peer ${p} denied access: ${r}", ("p", peer_str)("r", deny_reason_to_string(denial.reason)));
            }

            sock.close();
        } catch (const fc::exception& e) {
            std::cerr << "   Peer " << peer_str << ": connection failed (" << e.to_string() << ")\n";
            wlog("Failed to query peer ${p}: ${e}", ("p", peer_str)("e", e.to_detail_string()));
        } catch (const std::exception& e) {
            std::cerr << "   Peer " << peer_str << ": connection failed (" << e.what() << ")\n";
            wlog("Failed to query peer ${p}: ${e}", ("p", peer_str)("e", e.what()));
        } catch (...) {
            std::cerr << "   Peer " << peer_str << ": connection failed (unknown exception)\n";
            wlog("Failed to query peer ${p}: unknown exception", ("p", peer_str));
        }
    }

    if (available_peers.empty()) {
        if (skipped_below_floor > 0) {
            // Every peer offered a state at or below what we already have: there is nothing
            // to download, and saying "from genesis" here would be a lie about the cause.
            wlog(CLOG_YELLOW "All ${n} peer snapshot(s) are at or below our own head/LIB ${f} — "
                 "refusing to rewind, continuing with P2P" CLOG_RESET, ("n", skipped_below_floor)("f", own_floor));
            std::cerr << "   All peer snapshots are at or below our own head/LIB " << own_floor
                      << " — refusing to rewind. Continuing with P2P sync.\n";
        } else {
            wlog("No trusted peers have snapshots available. Falling back to P2P genesis sync.");
            std::cerr << "   No peers have snapshots available. Will sync from genesis via P2P.\n";
        }
        return std::string();  // empty = no snapshot downloaded
    }

    // Sort peers by block_num descending so we try the best first
    std::sort(available_peers.begin(), available_peers.end(),
        [](const peer_info& a, const peer_info& b) { return a.block_num > b.block_num; });

    std::string dir = snapshot_dir;
    if (!boost::filesystem::exists(dir)) {
        boost::filesystem::create_directories(dir);
        ilog(CLOG_YELLOW "Created snapshot directory: ${d}" CLOG_RESET, ("d", dir));
    }
    std::string temp_path = dir + "/snapshot-download-temp.vizjson";

    // Phase 2: Download snapshot in chunks — iterate peers from best to worst,
    // falling back to the next peer if download or checksum verification fails.
    while (!available_peers.empty()) {
        auto best = available_peers.begin();

        ilog(CLOG_YELLOW "Selected peer ${p} with snapshot at block ${b} (${s} bytes)" CLOG_RESET,
             ("p", best->endpoint_str)("b", best->block_num)("s", best->compressed_size));
        std::cerr << "   Selected peer " << best->endpoint_str
                  << " (block " << best->block_num
                  << ", " << (best->compressed_size / 1048576) << " MB)\n";

        // Brief delay to allow server-side cleanup of Phase 1 session.
        std::this_thread::sleep_for(std::chrono::seconds(2));

        std::cerr << "   Downloading snapshot...\n";

        try {
            asio_tcp_socket sock;

            // Connect with retry — the server may briefly reject if Phase 1 session
            // cleanup hasn't completed yet (anti-spam duplicate session check).
            const int max_connect_retries = 3;
            for (int retry = 0; retry < max_connect_retries; ++retry) {
                if (sock.connect_to_endpoint(best->endpoint_str, SNAPSHOT_PEER_TIMEOUT)) break;
                if (retry + 1 >= max_connect_retries) {
                    FC_THROW("Failed to connect to peer ${p} after ${m} attempts",
                        ("p", best->endpoint_str)("m", max_connect_retries));
                }
                wlog("Phase 2 connect to ${p} failed (attempt ${a}/${m}), retrying...",
                     ("p", best->endpoint_str)("a", retry + 1)("m", max_connect_retries));
                std::cerr << "   Connect retry " << (retry + 1) << "/" << max_connect_retries << "...\n";
                sock.close();
                std::this_thread::sleep_for(std::chrono::seconds(2));
            }

            // Request info again to establish session
            try {
                send_message_empty(sock, snapshot_info_request);
            } catch (const fc::exception& e) {
                auto rej_result = read_message_with_timeout(sock, 256 * 1024, fc::seconds(5));
                if (std::get<0>(rej_result) && std::get<1>(rej_result) == snapshot_access_denied) {
                    auto denial = unpack_from_vec<snapshot_access_denied_data>(std::get<2>(rej_result));
                    FC_THROW("Peer ${p} denied access during Phase 2: ${r}",
                        ("p", best->endpoint_str)("r", deny_reason_to_string(denial.reason)));
                }
                FC_THROW("Failed to send Phase 2 info request to peer ${p}: ${e}",
                    ("p", best->endpoint_str)("e", e.to_detail_string()));
            } catch (const std::exception& e) {
                auto rej_result = read_message_with_timeout(sock, 256 * 1024, fc::seconds(5));
                if (std::get<0>(rej_result) && std::get<1>(rej_result) == snapshot_access_denied) {
                    auto denial = unpack_from_vec<snapshot_access_denied_data>(std::get<2>(rej_result));
                    FC_THROW("Peer ${p} denied access during Phase 2: ${r}",
                        ("p", best->endpoint_str)("r", deny_reason_to_string(denial.reason)));
                }
                FC_THROW("Failed to send Phase 2 info request to peer ${p}: ${e}",
                    ("p", best->endpoint_str)("e", e.what()));
            }
            auto info_result = read_message_with_timeout(sock, 256 * 1024, SNAPSHOT_PEER_TIMEOUT);
            FC_ASSERT(std::get<0>(info_result), "Timeout waiting for peer response during download");

            if (std::get<1>(info_result) == snapshot_access_denied) {
                auto denial = unpack_from_vec<snapshot_access_denied_data>(std::get<2>(info_result));
                FC_THROW("Peer ${p} denied access during Phase 2: ${r}",
                    ("p", best->endpoint_str)("r", deny_reason_to_string(denial.reason)));
            }

            FC_ASSERT(std::get<1>(info_result) == snapshot_info_reply, "Unexpected response from peer during download");

            auto info2 = unpack_from_vec<snapshot_info_reply_data>(std::get<2>(info_result));

            // Refresh metadata from Phase 2 in case the peer's snapshot changed since Phase 1
            best->block_num = info2.block_num;
            best->checksum = info2.checksum;
            best->compressed_size = info2.compressed_size;

            FC_ASSERT(best->compressed_size <= MAX_SNAPSHOT_SIZE,
                "Snapshot too large: ${s} bytes exceeds limit of ${l} bytes",
                ("s", best->compressed_size)("l", MAX_SNAPSHOT_SIZE));

            std::ofstream out(temp_path, std::ios::binary);
            FC_ASSERT(out.is_open(), "Failed to create temp file for snapshot download: ${p}", ("p", temp_path));

            uint64_t total_size = best->compressed_size;
            uint64_t offset = 0;
            const uint32_t chunk_size = 1048576; // 1 MB chunks
            int last_printed_percent = -1;
            auto download_start = fc::time_point::now();

            while (offset < total_size) {
                snapshot_data_request_data req;
                req.block_num = best->block_num;
                req.offset = offset;
                req.chunk_size = chunk_size;

                try {
                    send_message(sock, snapshot_data_request, pack_to_vec(req));
                } catch (const fc::exception& e) {
                    FC_THROW("Failed to send chunk request to peer ${p} at offset ${o}: ${e}",
                        ("p", best->endpoint_str)("o", offset)("e", e.to_detail_string()));
                } catch (const std::exception& e) {
                    FC_THROW("Failed to send chunk request to peer ${p} at offset ${o}: ${e}",
                        ("p", best->endpoint_str)("o", offset)("e", e.what()));
                }

                auto data_result = read_message_with_timeout(sock, 64 * 1024 * 1024, fc::minutes(5));
                FC_ASSERT(std::get<0>(data_result), "Timeout waiting for chunk data from peer");
                FC_ASSERT(std::get<1>(data_result) == snapshot_data_reply, "Unexpected response during chunk download");

                auto reply = unpack_from_vec<snapshot_data_reply_data>(std::get<2>(data_result));

                if (!reply.data.empty()) {
                    out.write(reply.data.data(), reply.data.size());
                    offset += reply.data.size();
                }

                uint32_t percent = total_size > 0 ? static_cast<uint32_t>(offset * 100 / total_size) : 100;
                if (static_cast<int>(percent) != last_printed_percent && (percent % 5 == 0 || reply.is_last)) {
                    std::cerr << "   Downloaded " << (offset / 1048576) << "/" << (total_size / 1048576) << " MB (" << percent << "%)\n";
                    last_printed_percent = static_cast<int>(percent);
                }
                ilog(CLOG_YELLOW "Downloaded ${offset}/${total} bytes (${pct}%)" CLOG_RESET,
                     ("offset", offset)("total", total_size)("pct", percent));

                if (reply.is_last) break;
            }

            out.flush();
            out.close();
            sock.close();

            auto download_elapsed = double((fc::time_point::now() - download_start).count()) / 1000000.0;
            std::cerr << "   Download complete: " << (offset / 1048576) << " MB in " << download_elapsed << " sec\n";
            ilog(CLOG_YELLOW "Download complete: ${s} bytes in ${t} sec" CLOG_RESET, ("s", offset)("t", download_elapsed));

            // Verify checksum by streaming file in chunks
            std::cerr << "   Verifying checksum...\n";
            {
                std::ifstream verify_in(temp_path, std::ios::binary);
                FC_ASSERT(verify_in.is_open(), "Failed to open downloaded snapshot for verification");

                fc::sha256::encoder enc;
                std::vector<char> buf(1048576);  // heap: macOS secondary threads get a 512 KB stack
                while (verify_in.good()) {
                    verify_in.read(buf.data(), buf.size());
                    auto n = verify_in.gcount();
                    if (n > 0) {
                        enc.write(buf.data(), static_cast<uint32_t>(n));
                    }
                }
                verify_in.close();

                fc::sha256 computed = enc.result();
                FC_ASSERT(computed == best->checksum,
                    "Snapshot checksum mismatch after download: computed=${c}, expected=${e}",
                    ("c", std::string(computed))("e", std::string(best->checksum)));
            }
            ilog(CLOG_YELLOW "Snapshot checksum verified" CLOG_RESET);
            std::cerr << "   Checksum verified OK\n";

            // Phase 1 measured the floor before the download started; fetching a multi-GB
            // snapshot takes minutes, and our head may have grown past it since. Wiping the
            // state now would roll back blocks already applied -- the very thing the floor
            // guard exists to prevent. Re-measure immediately before the file can be picked
            // for import, and discard it rather than leave a stale snapshot-block-* in the
            // directory that --snapshot-auto-latest would pick up on the next start.
            const uint32_t recheck_floor = detail::read_own_snapshot_floor(db);
            if (!snapshot_ahead_of_floor(recheck_floor, best->block_num)) {
                std::cerr << "   Snapshot at block " << best->block_num
                          << " fell behind our own head/LIB " << recheck_floor
                          << " during the download — discarding it\n";
                wlog(CLOG_RED "Downloaded snapshot at block ${b} fell behind our own head/LIB ${f} "
                     "during the download; discarding it instead of rewinding" CLOG_RESET,
                     ("b", best->block_num)("f", recheck_floor));
                boost::filesystem::remove(temp_path);
                return std::string();
            }

            // Rename to final path
            std::string final_path = dir + "/snapshot-block-" + std::to_string(best->block_num) + ".vizjson";
            boost::filesystem::rename(temp_path, final_path);

            std::cerr << "   Snapshot saved to " << final_path << "\n";
            ilog(CLOG_YELLOW "Snapshot saved to ${p}" CLOG_RESET, ("p", final_path));
            return final_path;

        } catch (const fc::assert_exception& e) {
            // Checksum mismatch or other assert — remove this peer and try the next one
            elog("Snapshot download from peer ${p} failed (assert): ${e}. Trying next peer...",
                 ("p", best->endpoint_str)("e", e.to_detail_string()));
            std::cerr << "   Peer " << best->endpoint_str << " failed verification: " << e.to_string() << "\n"
                      << "   Trying next trusted peer...\n";
        } catch (const fc::exception& e) {
            elog("Snapshot download from peer ${p} failed: ${e}. Trying next peer...",
                 ("p", best->endpoint_str)("e", e.to_detail_string()));
            std::cerr << "   Peer " << best->endpoint_str << " failed: " << e.to_string() << "\n"
                      << "   Trying next trusted peer...\n";
        } catch (const std::exception& e) {
            elog("Snapshot download from peer ${p} failed: ${e}. Trying next peer...",
                 ("p", best->endpoint_str)("e", e.what()));
            std::cerr << "   Peer " << best->endpoint_str << " failed: " << e.what() << "\n"
                      << "   Trying next trusted peer...\n";
        }

        // Cleanup temp file before trying next peer
        try {
            if (boost::filesystem::exists(temp_path)) {
                boost::filesystem::remove(temp_path);
            }
        } catch (...) {}

        // Remove failed peer and continue with the next best
        available_peers.erase(best);
    }

    wlog("All trusted peers exhausted. No valid snapshot downloaded.");
    std::cerr << "   All trusted peers exhausted. No valid snapshot available.\n";
    return std::string();
}

// ============================================================================
// Snapshot trusted-seeds diagnostic test
// ============================================================================

namespace {
    /// Accepts both "1.2.3.4:8092" and "peer.example.com:8092".
    fc::ip::endpoint resolve_peer_endpoint(const std::string& host_port) {
        try {
            return fc::ip::endpoint::from_string(host_port);
        } catch (...) {}

        auto colon = host_port.rfind(':');
        FC_ASSERT(colon != std::string::npos, "Bad peer endpoint '${e}', expected host:port", ("e", host_port));
        const std::string host = host_port.substr(0, colon);
        unsigned long parsed = 0;
        try {
            parsed = std::stoul(host_port.substr(colon + 1));
        } catch (...) {
            FC_THROW("Bad port in peer endpoint '${e}'", ("e", host_port));
        }
        FC_ASSERT(parsed > 0 && parsed <= 65535, "Bad port in peer endpoint '${e}'", ("e", host_port));
        const uint16_t port = static_cast<uint16_t>(parsed);
        auto eps = fc::resolve(host, port);
        FC_ASSERT(!eps.empty(), "Cannot resolve peer host '${h}'", ("h", host));
        return eps.front();
    }
}

void snapshot_plugin::plugin_impl::test_all_trusted_peers() {
    const size_t n_peers = trusted_snapshot_peers.size();
    std::cerr << "\n[test-trusted-seeds] Testing " << n_peers << " trusted peer(s)...\n";
    ilog("[test-trusted-seeds] Testing ${n} trusted peer(s)", ("n", n_peers));

    // Result record for summary table
    struct peer_result {
        std::string endpoint;
        std::string status;       // REACHABLE, NO_SNAPSHOT, TIMEOUT, ERROR
        double connect_ms  = -1;
        double latency_ms  = -1;
        double speed_kbps  = -1;
        uint32_t block_num = 0;
        uint64_t size_mb   = 0;
    };
    std::vector<peer_result> results;

    for (size_t idx = 0; idx < n_peers; ++idx) {
        const std::string& peer_str = trusted_snapshot_peers[idx];
        peer_result res;
        res.endpoint = peer_str;

        std::cerr << "\n[test-trusted-seeds] Peer " << (idx + 1) << "/" << n_peers << ": " << peer_str << "\n";
        ilog("[test-trusted-seeds] Probing peer ${p}", ("p", peer_str));

        try {
            fc::tcp_socket sock;
            // The real sync path (asio_tcp_socket::connect_to_endpoint) resolves DNS, so a
            // host:port peer works there — but this diagnostic used to parse the endpoint as a
            // literal IP only and reported every hostname from the docs as ERROR.
            auto ep = resolve_peer_endpoint(peer_str);

            // --- 1. Measure TCP connect time ---
            auto t_connect_start = fc::time_point::now();
            auto connect_future = fc::async([&sock, &ep]() {
                sock.connect_to(ep);
            });
            try {
                connect_future.wait(SNAPSHOT_PEER_TIMEOUT);
            } catch (const fc::timeout_exception&) {
                res.status = "TIMEOUT";
                std::cerr << "  Connection: timeout (" << (SNAPSHOT_PEER_TIMEOUT.count() / 1000000) << "s)\n";
                results.push_back(res);
                continue;
            }
            auto t_connect_end = fc::time_point::now();
            res.connect_ms = double((t_connect_end - t_connect_start).count()) / 1000.0;
            std::cerr << "  Connection: " << int(res.connect_ms) << " ms\n";

            // --- 2. Measure info-request round-trip latency ---
            auto t_latency_start = fc::time_point::now();
            try {
                send_message_empty(sock, snapshot_info_request);
            } catch (const std::exception& se) {
                // Send failed — server may have rejected with access-denied message
                auto rej_result = read_message_with_timeout(sock, 256 * 1024, fc::seconds(5));
                if (std::get<0>(rej_result) && std::get<1>(rej_result) == snapshot_access_denied) {
                    auto denial = unpack_from_vec<snapshot_access_denied_data>(std::get<2>(rej_result));
                    res.status = "DENIED";
                    std::cerr << "  Access denied: " << deny_reason_to_string(denial.reason) << "\n";
                    wlog("[test-trusted-seeds] peer ${p} denied: ${r}", ("p", peer_str)("r", deny_reason_to_string(denial.reason)));
                } else {
                    res.status = "ERROR";
                    std::cerr << "  Send failed: " << se.what() << "\n";
                }
                sock.close();
                results.push_back(res);
                continue;
            }

            auto resp = read_message_with_timeout(sock, 256 * 1024, SNAPSHOT_PEER_TIMEOUT);
            auto t_latency_end = fc::time_point::now();

            if (!std::get<0>(resp)) {
                res.status = "TIMEOUT";
                std::cerr << "  Info response: timeout\n";
                sock.close();
                results.push_back(res);
                continue;
            }
            res.latency_ms = double((t_latency_end - t_latency_start).count()) / 1000.0;
            std::cerr << "  Latency (info request): " << int(res.latency_ms) << " ms\n";

            uint32_t resp_type = std::get<1>(resp);

            if (resp_type == snapshot_not_available) {
                res.status = "NO_SNAPSHOT";
                std::cerr << "  Snapshot: not available\n";
                sock.close();
                results.push_back(res);
                continue;
            }

            if (resp_type == snapshot_access_denied) {
                auto denial = unpack_from_vec<snapshot_access_denied_data>(std::get<2>(resp));
                res.status = "DENIED";
                std::cerr << "  Access denied: " << deny_reason_to_string(denial.reason) << "\n";
                wlog("[test-trusted-seeds] peer ${p} denied: ${r}", ("p", peer_str)("r", deny_reason_to_string(denial.reason)));
                sock.close();
                results.push_back(res);
                continue;
            }

            if (resp_type != snapshot_info_reply) {
                res.status = "ERROR";
                std::cerr << "  Unexpected response type: " << resp_type << "\n";
                sock.close();
                results.push_back(res);
                continue;
            }

            auto info = unpack_from_vec<snapshot_info_reply_data>(std::get<2>(resp));
            res.block_num = info.block_num;
            res.size_mb   = info.compressed_size / (1024 * 1024);
            std::cerr << "  Snapshot: block " << info.block_num
                      << ", size " << res.size_mb << " MB"
                      << ", checksum " << std::string(info.checksum).substr(0, 12) << "...\n";

            // --- 3. Measure download speed with a single 1 MB chunk ---
            if (info.compressed_size > 0) {
                snapshot_data_request_data req;
                req.block_num  = info.block_num;
                req.offset     = 0;
                req.chunk_size = 1048576; // 1 MB

                auto t_speed_start = fc::time_point::now();
                bool speed_ok = true;
                try {
                    send_message(sock, snapshot_data_request, pack_to_vec(req));
                } catch (const std::exception& se) {
                    speed_ok = false;
                    std::cerr << "  Speed test: send failed: " << se.what() << "\n";
                }

                if (speed_ok) {
                    auto chunk_result = read_message_with_timeout(sock, 64 * 1024 * 1024, fc::minutes(5));
                    if (std::get<0>(chunk_result) && std::get<1>(chunk_result) == snapshot_data_reply) {
                        auto chunk = unpack_from_vec<snapshot_data_reply_data>(std::get<2>(chunk_result));
                        double elapsed_sec = double((fc::time_point::now() - t_speed_start).count()) / 1000000.0;
                        if (elapsed_sec > 0.0 && !chunk.data.empty()) {
                            res.speed_kbps = (chunk.data.size() / 1024.0) / elapsed_sec;
                        }
                        std::cerr << "  Download speed (1 MB probe): " << int(res.speed_kbps) << " KB/s\n";
                    } else {
                        std::cerr << "  Speed test: no chunk response\n";
                    }
                }
            }

            res.status = "REACHABLE";
            sock.close();

        } catch (const fc::exception& e) {
            res.status = "ERROR";
            std::cerr << "  Error: " << e.to_detail_string() << "\n";
            wlog("[test-trusted-seeds] peer ${p} error: ${e}", ("p", peer_str)("e", e.to_detail_string()));
        } catch (const std::exception& e) {
            res.status = "ERROR";
            std::cerr << "  Error: " << e.what() << "\n";
            wlog("[test-trusted-seeds] peer ${p} error: ${e}", ("p", peer_str)("e", e.what()));
        }

        results.push_back(res);
    }

    // --- Summary table ---
    std::cerr << "\n=== Trusted Seeds Test Summary ==="
                 " (" << n_peers << " peer(s))\n";
    ilog("[test-trusted-seeds] Summary:");
    for (const auto& r : results) {
        std::string line = "  " + r.endpoint;
        // pad endpoint to 26 chars for alignment
        while (line.size() < 28) line += ' ';
        line += r.status;
        while (line.size() < 42) line += ' ';
        if (r.connect_ms >= 0)
            line += "connect=" + std::to_string(int(r.connect_ms)) + "ms  ";
        if (r.latency_ms >= 0)
            line += "latency=" + std::to_string(int(r.latency_ms)) + "ms  ";
        if (r.speed_kbps >= 0)
            line += "speed=" + std::to_string(int(r.speed_kbps)) + "KB/s  ";
        if (r.block_num > 0)
            line += "block=" + std::to_string(r.block_num) + "  ";
        if (r.size_mb > 0)
            line += "size=" + std::to_string(r.size_mb) + "MB";
        std::cerr << line << "\n";
        ilog("[test-trusted-seeds] ${l}", ("l", line));
    }
    std::cerr << "\nTest complete. Exiting.\n";
    ilog("[test-trusted-seeds] Test complete. Exiting.");

    appbase::app().quit();
}

// ============================================================================
// Plugin interface
// ============================================================================

snapshot_plugin::snapshot_plugin() = default;
snapshot_plugin::~snapshot_plugin() = default;

void snapshot_plugin::set_program_options(
    bpo::options_description& cli,
    bpo::options_description& cfg
) {
    cfg.add_options()
        ("snapshot-at-block", bpo::value<uint32_t>()->default_value(0),
            "Create snapshot when the specified block number is reached")
        ("snapshot-every-n-blocks", bpo::value<uint32_t>()->default_value(0),
            "Automatically create a snapshot every N blocks (0 = disabled)")
        ("snapshot-dir", bpo::value<std::string>()->default_value(""),
            "Directory for auto-generated snapshot files (default: <data-dir>/snapshots)")
        ("snapshot-max-age-days", bpo::value<uint32_t>()->default_value(90),
            "Delete snapshots older than N days after creating a new one (0 = disabled)")
        ("snapshot-include-pm-meta", bpo::value<bool>()->default_value(true),
            "Serialize the (non-consensus) prediction-market metadata index (titles/images/tags/event) "
            "into snapshots so it survives DLT block-log rotation and snapshot hand-off. Disable to keep "
            "snapshots smaller; importers then rebuild meta from pm_create_market ops (live seed + DLT backfill).")
        ("snapshot-pm-legacy-residual", bpo::value<int64_t>()->default_value(0),
            "Tolerated PM token-supply invariant residual (raw) when importing a snapshot. Default 0 = "
            "strict (satoshi-exact), required for mainnet/fresh chains. Set to a testnet snapshot's known "
            "frozen pre-fix dust (e.g. -9079) only to import that specific legacy state; any OTHER drift "
            "still fails import.")
        ("allow-snapshot-serving", bpo::value<bool>()->default_value(false),
            "Enable serving snapshots over TCP to other nodes")
        ("allow-snapshot-serving-only-trusted", bpo::value<bool>()->default_value(false),
            "Restrict snapshot serving to trusted IPs only (from snapshot-serve-allow-ip list)")
("disable-snapshot-anti-spam", bpo::value<bool>()->default_value(false),
            "Disable anti-spam checks for snapshot serving (rate limits, session limits). Use only on trusted networks.")
        ("snapshot-serve-endpoint", bpo::value<std::string>()->default_value("0.0.0.0:8092"),
            "TCP endpoint for the snapshot serving listener")
("snapshot-serve-allow-ip", bpo::value<std::vector<std::string>>()->composing(),
            "IP address allowed to connect for snapshot serving (used with allow-snapshot-serving-only-trusted). "
            "Can be specified multiple times. IMPORTANT: These are the IPs of the CLIENTS that connect to you, "
            "NOT your own IP or the IPs in trusted-snapshot-peer.")
        ("trusted-snapshot-peer", bpo::value<std::vector<std::string>>()->composing(),
            "Trusted peer endpoint for snapshot sync (IP:port). Can be specified multiple times.")
        ("sync-snapshot-from-trusted-peer", bpo::value<bool>()->default_value(false),
            "Download and load snapshot from trusted peers on empty state (requires trusted-snapshot-peer)")
        ("enable-stalled-sync-detection", bpo::value<bool>()->default_value(false),
            "Enable automatic detection of stalled sync and re-download snapshot from trusted peers (DLT mode)")
        ("stalled-sync-timeout-minutes", bpo::value<uint32_t>()->default_value(5),
            "Timeout in minutes before considering sync stalled and triggering re-download (requires enable-stalled-sync-detection)")
        ("test-trusted-seeds", bpo::value<bool>()->default_value(false),
            "Test connectivity to all trusted-snapshot-peer endpoints at startup: reports TCP connect time, "
            "info-request latency, and 1 MB download speed. Node exits after testing.")
    ;
    cli.add_options()
        ("snapshot", bpo::value<std::string>(),
            "Load state from snapshot file instead of replaying blockchain")
        ("snapshot-auto-latest", bpo::bool_switch()->default_value(false),
            "Auto-discover the latest snapshot in snapshot-dir (use with --replay-from-snapshot)")
        ("allow-snapshot-rewind", bpo::value<bool>()->default_value(false),
            "Allow importing a snapshot at or below this node's head/LIB. Refused by default: "
            "the import would rewind final state.")
        ("create-snapshot", bpo::value<std::string>(),
            "Create a snapshot file at the specified path and exit")
    ;
}

void snapshot_plugin::plugin_initialize(const bpo::variables_map& options) {
    ilog("snapshot plugin: initializing");

    my = std::make_unique<plugin_impl>();

    if (options.count("snapshot")) {
        my->snapshot_path = options.at("snapshot").as<std::string>();
        ilog("Snapshot load path: ${p}", ("p", my->snapshot_path));
    }

    // snapshot-dir must be parsed BEFORE --snapshot-auto-latest,
    // because find_latest_snapshot() reads snapshot_dir to locate files.
    if (options.count("snapshot-dir")) {
        my->snapshot_dir = options.at("snapshot-dir").as<std::string>();
    }
    // If snapshot-dir is not set, default to <data_dir>/snapshots
    if (my->snapshot_dir.empty()) {
        my->snapshot_dir = (appbase::app().data_dir() / "snapshots").string();
    }
    // Ensure the snapshot directory exists
    if (!boost::filesystem::exists(my->snapshot_dir)) {
        boost::filesystem::create_directories(my->snapshot_dir);
        ilog("Created default snapshot directory: ${d}", ("d", my->snapshot_dir));
    }
    ilog("Snapshot directory: ${d}", ("d", my->snapshot_dir));

    my->snapshot_auto_latest = options.at("snapshot-auto-latest").as<bool>();
    my->allow_snapshot_rewind = options.at("allow-snapshot-rewind").as<bool>();

    if (options.count("snapshot-include-pm-meta")) {
        my->include_pm_meta = options.at("snapshot-include-pm-meta").as<bool>();
        ilog("Snapshot PM metadata section: ${e}", ("e", my->include_pm_meta ? "ENABLED" : "disabled"));
    }
    if (options.count("snapshot-pm-legacy-residual")) {
        my->pm_supply_legacy_residual = options.at("snapshot-pm-legacy-residual").as<int64_t>();
        if (my->pm_supply_legacy_residual != 0)
            wlog("Snapshot PM supply invariant anchored to legacy residual ${r} (non-strict); MUST be 0 on mainnet/fresh chains",
                 ("r", my->pm_supply_legacy_residual));
    }
    if (my->snapshot_auto_latest) {
        if (my->snapshot_path.empty()) {
            // Auto-discover latest snapshot in snapshot-dir
            fc::path latest = my->find_latest_snapshot();
            if (!latest.string().empty()) {
                my->snapshot_path = latest.string();
                ilog("Auto-discovered latest snapshot: ${p}", ("p", my->snapshot_path));
            } else {
                elog("--snapshot-auto-latest but no snapshots found in snapshot-dir");
            }
        } else {
            ilog("--snapshot-auto-latest ignored: --snapshot already specified with ${p}", ("p", my->snapshot_path));
        }
    }

    if (options.count("create-snapshot")) {
        my->create_snapshot_path = options.at("create-snapshot").as<std::string>();
        ilog("Snapshot creation path: ${p}", ("p", my->create_snapshot_path));
    }

    if (options.count("snapshot-at-block")) {
        my->snapshot_at_block = options.at("snapshot-at-block").as<uint32_t>();
    }

    if (options.count("snapshot-every-n-blocks")) {
        my->snapshot_every_n_blocks = options.at("snapshot-every-n-blocks").as<uint32_t>();
        if (my->snapshot_every_n_blocks > 0) {
            ilog("Periodic snapshots enabled: every ${n} blocks", ("n", my->snapshot_every_n_blocks));
        }
    }

    if (options.count("snapshot-max-age-days")) {
        my->snapshot_max_age_days = options.at("snapshot-max-age-days").as<uint32_t>();
        if (my->snapshot_max_age_days > 0) {
            ilog("Snapshot rotation enabled: delete snapshots older than ${d} days", ("d", my->snapshot_max_age_days));
        }
    }

    // Snapshot P2P sync config
    my->allow_snapshot_serving = options.at("allow-snapshot-serving").as<bool>();
    my->allow_snapshot_serving_only_trusted = options.at("allow-snapshot-serving-only-trusted").as<bool>();
    my->disable_snapshot_anti_spam = options.at("disable-snapshot-anti-spam").as<bool>();
    my->snapshot_serve_endpoint_str = options.at("snapshot-serve-endpoint").as<std::string>();
    my->sync_snapshot_from_trusted_peer = options.at("sync-snapshot-from-trusted-peer").as<bool>();

    // Stalled sync detection config
    my->enable_stalled_sync_detection = options.at("enable-stalled-sync-detection").as<bool>();
    my->stalled_sync_timeout_minutes = options.at("stalled-sync-timeout-minutes").as<uint32_t>();
    if (my->enable_stalled_sync_detection) {
        ilog("Stalled sync detection enabled: timeout ${m} minutes", ("m", my->stalled_sync_timeout_minutes));
    }

    // Trusted seeds diagnostic test
    my->test_trusted_seeds = options.at("test-trusted-seeds").as<bool>();
    if (my->test_trusted_seeds) {
        ilog("test-trusted-seeds enabled: will probe all trusted peers at startup and exit");
    }

    if (options.count("trusted-snapshot-peer")) {
        my->trusted_snapshot_peers = options.at("trusted-snapshot-peer").as<std::vector<std::string>>();
        if (!my->trusted_snapshot_peers.empty()) {
            ilog("Trusted snapshot peers: ${n} configured (for downloading snapshots FROM)",
                 ("n", my->trusted_snapshot_peers.size()));
        }
    }

    // Parse trusted IPs for server-side trust enforcement
    // These are the IPs of CLIENTS that are allowed to connect and download snapshots.
    // IMPORTANT: This is separate from trusted-snapshot-peer, which lists the servers
    // this node connects TO as a client. The IPs here are the clients that connect to US.
    if (options.count("snapshot-serve-allow-ip")) {
        auto allow_ips = options.at("snapshot-serve-allow-ip").as<std::vector<std::string>>();
        for (const auto& ip_str : allow_ips) {
            try {
                auto addr = fc::ip::address(ip_str);
                my->trusted_ips.insert(static_cast<uint32_t>(addr));
                ilog("Snapshot serve: allowed IP ${ip}", ("ip", ip_str));
            } catch (const fc::exception& e) {
                wlog("Failed to parse snapshot-serve-allow-ip '${p}': ${e}",
                     ("p", ip_str)("e", e.to_detail_string()));
            }
        }
    }

    if (my->allow_snapshot_serving) {
        ilog("Snapshot serving enabled on ${ep}", ("ep", my->snapshot_serve_endpoint_str));
        if (my->allow_snapshot_serving_only_trusted) {
            if (my->trusted_ips.empty()) {
                elog(CLOG_RED "Snapshot serving is restricted to trusted IPs only, but NO IPs are configured! "
                     "Set snapshot-serve-allow-ip to the IPs of clients that should be allowed to download. "
                     "All connections will be rejected until IPs are added." CLOG_RESET);
            } else {
                ilog("Snapshot serving restricted to trusted IPs only (${n} IPs):",
                     ("n", my->trusted_ips.size()));
                for (auto ip_u32 : my->trusted_ips) {
                    ilog("  Allowed client IP: ${ip}", ("ip", std::string(fc::ip::address(ip_u32))));
                }
            }
        } else {
            ilog("Snapshot serving open to anyone (public gate)");
        }
        if (my->disable_snapshot_anti_spam) {
            ilog("Snapshot anti-spam DISABLED — no rate limits or session limits enforced");
        }
    }

    // Register snapshot loading callback on the chain plugin.
    // Always registered so that attempt_auto_recovery() can use it at runtime,
    // even when the node started without --snapshot/--snapshot-auto-latest.
    // The snapshot path is passed as an argument by do_snapshot_load().
    // initialize_hardforks() is called by do_snapshot_load() after this callback returns.
    {
        auto& chain_plug = appbase::app().get_plugin<chain::plugin>();
        chain_plug.snapshot_load_callback = [this, &chain_plug](const fc::path& snap_path) {
            ilog("Loading state from snapshot: ${p}", ("p", snap_path));
            auto start = fc::time_point::now();
            try {
                my->load_snapshot(snap_path);
            } catch (const snapshot_rewind_refused& e) {
                // The refusal itself wrote nothing — but whether there is still a state to
                // keep is a MEASUREMENT, not an assumption: on --replay-from-snapshot the
                // caller already reset the database (open_from_snapshot wipes before this
                // callback), so the floor is 0 and promising the operator "state kept"
                // would send them looking for a chain the node no longer has.
                const uint32_t kept_floor = detail::read_own_snapshot_floor(my->db);
                if (kept_floor > 0) {
                    wlog("Snapshot ${p} refused (older than our head/LIB ${f}) — continuing with existing state: ${e}",
                         ("p", snap_path.string())("f", kept_floor)("e", e.what()));
                    std::cerr << "   Keeping existing state, snapshot import skipped\n";
                } else {
                    wlog("Snapshot ${p} refused (older than our head/LIB), but our state floor is 0 — "
                         "the database was already reset for this import, so there was nothing left to keep: ${e}",
                         ("p", snap_path.string())("e", e.what()));
                    std::cerr << "   Snapshot import skipped; state floor is 0 (database already reset for this import)\n";
                }
                return;
            } catch (...) {
                elog("Snapshot load failed — wiping corrupted shared memory before restart");
                try {
                    chain_plug.wipe_state();
                } catch (const std::exception& wipe_err) {
                    elog("Failed to wipe shared memory: ${e}", ("e", wipe_err.what()));
                }
                throw;
            }
            auto elapsed = (fc::time_point::now() - start).count() / 1000000.0;
            ilog("Snapshot loaded successfully at block ${n}, elapsed time ${t} sec",
                ("n", my->db.head_block_num())("t", elapsed));
        };

        // The validator's DLT minority-fork escalation asks the recovery decision here instead
        // of calling attempt_auto_recovery() itself: a node's own periodic snapshots are always
        // behind its head, so a local snapshot can never replace a stuck state — the state has
        // to come from a trusted peer. This callback starts that download path and reports
        // whether it could be started at all; the reason for a refusal is logged here.
        chain_plug.snapshot_force_recovery_callback = [this]() {
            return request_forced_recovery();
        };
    }

    // Register snapshot creation callback on the chain plugin.
    // This ensures the snapshot is created AFTER full DB load (including replay),
    // but BEFORE on_sync() — so P2P/validator never start.
    if (!my->create_snapshot_path.empty()) {
        auto& chain_plug = appbase::app().get_plugin<chain::plugin>();
        chain_plug.snapshot_create_callback = [this]() {
            ilog("Creating snapshot at: ${p}", ("p", my->create_snapshot_path));
            auto start = fc::time_point::now();
            my->create_snapshot(fc::path(my->create_snapshot_path));
            auto elapsed = (fc::time_point::now() - start).count() / 1000000.0;
            ilog("Snapshot created successfully, elapsed time ${t} sec. Shutting down...", ("t", elapsed));
            appbase::app().quit();
        };
    }

    // Register P2P snapshot sync callback on the chain plugin.
    // When state is empty (head_block_num == 0), download and load snapshot from trusted peers.
    if (my->sync_snapshot_from_trusted_peer && !my->trusted_snapshot_peers.empty()) {
        ilog("P2P snapshot sync enabled: will download from trusted peers on empty state");
        auto& chain_plug = appbase::app().get_plugin<chain::plugin>();
        chain_plug.snapshot_p2p_sync_callback = [this, &chain_plug]() {
            // download_snapshot_from_peers() and the load/retry loop run on a
            // dedicated native std::thread — a real OS thread with a guard-page-
            // backed stack — NOT on an fc fiber. The network client uses
            // synchronous boost::asio (see asio_tcp_socket) rather than
            // fc::tcp_socket/fc::async, so it needs no fc fiber scheduler. This
            // avoids the MSVC stack-probe / table-based-SEH unwinding faults that
            // abort large, exception-heavy frames when they run on fc's guard-
            // page-less boost.context fiber stacks. The callback runs on the MAIN
            // thread during chain plugin_startup() and blocks on join() until the
            // download+load completes, matching the previous blocking behavior.
            const uint32_t retry_interval_sec = my->stalled_sync_timeout_minutes * 60;
            const uint32_t max_attempts = 3;

            try {
                std::thread download_thread([this, &chain_plug, max_attempts, retry_interval_sec]() {
                    try {
                        uint32_t attempt = 0;
                        while (attempt < max_attempts) {
                            ++attempt;
                            auto start = fc::time_point::now();
                            std::cerr << "   === P2P Snapshot Sync (attempt " << attempt << ") ===" << std::endl;
                            ilog("Requesting snapshot from trusted peers (attempt ${a})...", ("a", attempt));

                            std::string snapshot_path;
                            try {
                                snapshot_path = my->download_snapshot_from_peers();
                            } catch (const fc::exception& e) {
                                elog("Snapshot download failed: ${e}", ("e", e.to_detail_string()));
                            } catch (const std::exception& e) {
                                elog("Snapshot download failed: ${e}", ("e", e.what()));
                            } catch (...) {
                                elog("Snapshot download failed: unknown exception");
                            }

                            if (!snapshot_path.empty()) {
                                std::cerr << "   Clearing state and importing snapshot...\n";
                                ilog("Download complete, loading snapshot...");
                                try {
                                    my->load_snapshot(fc::path(snapshot_path));
                                    my->db.set_dlt_mode(true);  // Mark DLT mode — block_log stays empty
                                    my->db.initialize_hardforks();
                                } catch (const fc::exception& e) {
                                    // The CAUSE must be named: measured 01.11.2026 — a snapshot from
                                    // another chain failed here and the operator saw only "import
                                    // failed", while `--snapshot` on the same file printed
                                    // "header.chain_id == db.get_chain_id(): Chain ID mismatch …".
                                    // Falling back to genesis with the reason hidden made a plain
                                    // incompatibility look like a corrupt state wipe.
                                    elog("P2P snapshot import failed: ${e} — wiping shared memory before restart",
                                         ("e", e.to_detail_string()));
                                    try {
                                        chain_plug.wipe_state();
                                    } catch (const std::exception& wipe_err) {
                                        elog("Failed to wipe shared memory: ${e}", ("e", wipe_err.what()));
                                    }
                                    throw;
                                } catch (const std::exception& e) {
                                    elog("P2P snapshot import failed: ${e} — wiping shared memory before restart",
                                         ("e", e.what()));
                                    try {
                                        chain_plug.wipe_state();
                                    } catch (const std::exception& wipe_err) {
                                        elog("Failed to wipe shared memory: ${e}", ("e", wipe_err.what()));
                                    }
                                    throw;
                                } catch (...) {
                                    elog("P2P snapshot import failed: unknown exception — wiping shared memory before restart");
                                    try {
                                        chain_plug.wipe_state();
                                    } catch (const std::exception& wipe_err) {
                                        elog("Failed to wipe shared memory: ${e}", ("e", wipe_err.what()));
                                    }
                                    throw;
                                }
                                auto elapsed = (fc::time_point::now() - start).count() / 1000000.0;
                                std::cerr << "   === P2P Snapshot Sync complete (block "
                                          << my->db.head_block_num() << ", " << elapsed << " sec) ===\n";
                                ilog("P2P snapshot sync complete at block ${n}, elapsed ${t} sec",
                                    ("n", my->db.head_block_num())("t", elapsed));
                                return;
                            }

                            // No snapshot available — wait and retry
                            if (attempt < max_attempts) {
                                std::cerr << "   No snapshot available from trusted peers.\n"
                                          << "   Will retry in " << retry_interval_sec << " seconds...\n";
                                wlog("No snapshot available from trusted peers. Retrying in ${s} sec (attempt ${a})",
                                     ("s", retry_interval_sec)("a", attempt));
                                std::this_thread::sleep_for(std::chrono::seconds(retry_interval_sec));
                            }
                        }

                        // All attempts exhausted — fall back to normal P2P genesis sync
                        std::cerr << "   P2P snapshot sync failed after " << max_attempts
                                  << " attempts. Falling back to P2P genesis sync.\n";
                        wlog("P2P snapshot sync exhausted after ${n} attempts. "
                             "Node will sync from genesis via P2P.", ("n", max_attempts));
                    } catch (const fc::exception& e) {
                        // Never let an exception escape the thread function — that
                        // would call std::terminate. After wipe_state() the node
                        // continues with empty state and falls back to P2P genesis
                        // sync, so logging here preserves the previous behavior.
                        // The cause is printed too: "thread failed" alone sent the
                        // operator to genesis sync without saying why (01.11.2026).
                        elog("P2P snapshot download thread failed: ${e}", ("e", e.to_detail_string()));
                    } catch (const std::exception& e) {
                        elog("P2P snapshot download thread failed: ${e}", ("e", e.what()));
                    } catch (...) {
                        elog("P2P snapshot download thread failed: unknown exception");
                    }
                });
                download_thread.join();
            } catch (...) {
                elog("P2P snapshot download thread failed to start");
            }
        };
    } else if (!my->trusted_snapshot_peers.empty()) {
        ilog("P2P snapshot sync disabled (sync-snapshot-from-trusted-peer = false)");
    } else {
        ilog("No trusted-snapshot-peer configured. P2P snapshot sync not available.");
    }
}

void snapshot_plugin::plugin_startup() {
    ilog("snapshot plugin: starting");

    // A previous run cleared the database and did not finish importing (the marker is written
    // by load_snapshot right before it throws snapshot_import_left_partial_state). The chainbase
    // file keeps whatever that failure wrote, so a plain restart opens half a state that cannot
    // tell it is half. Refuse to start unless this run will actually replace the state — an
    // explicit snapshot import, or the empty-state download path.
    if (fc::exists(detail::partial_state_marker())) {
        bool state_will_be_replaced = !my->snapshot_path.empty();
        if (!state_will_be_replaced && my->sync_snapshot_from_trusted_peer) {
            bool head_readable = false;
            uint32_t head = 0;
            try {
                my->db.with_weak_read_lock([&]() {
                    head = my->db.head_block_num();
                });
                head_readable = true;
            } catch (...) {}
            // Only an EMPTY state takes the download path; on a populated partial state it never runs.
            state_will_be_replaced = head_readable && head == 0;
        }
        if (!state_will_be_replaced) {
            elog(CLOG_RED "FATAL: the previous run failed while importing a snapshot — the state on disk "
                 "is PARTIAL (marker: ${m}). Refusing to start on it. Restart with a snapshot import: "
                 "--replay-from-snapshot --snapshot-auto-latest (or move the state directory aside), "
                 "then remove the marker." CLOG_RESET, ("m", detail::partial_state_marker().string()));
            std::cerr << "   FATAL: partial state from a failed snapshot import; refusing to start. "
                      << "Marker: " << detail::partial_state_marker().string() << "\n";
            appbase::app().quit();
            return;
        }
        wlog("Partial-state marker found; this run imports a snapshot, which replaces the state: ${p}",
             ("p", my->snapshot_path.empty() ? std::string("(download from trusted peers)") : my->snapshot_path));
    }

    // Notify chain plugin that we're ready. If the chain plugin deferred snapshot
    // loading (because snapshot_load_callback wasn't registered yet during its startup),
    // this triggers the deferred load now.
    try {
        auto& chain_plug = appbase::app().get_plugin<chain::plugin>();
        chain_plug.trigger_snapshot_load();
    } catch (const std::runtime_error&) {
        // Chain plugin not registered — nothing to trigger
    }

    // A database that was opened normally (no import) is asked the same question the import
    // asks at its end: can every index still hand out an id that collides with nothing it
    // holds? State written by an older build can fail this while looking healthy — the
    // damage then appears at the first create(), as a uniqueness violation far from the
    // import that caused it. Refusing to start here is the whole point: a node that cannot
    // name its own next id must not produce blocks. Run AFTER the optional snapshot load
    // above, which performs its own check and may legitimately start from an empty state.
    detail::verify_all_index_cursors(my->db, "on startup");

    // Note: --snapshot loading is handled via snapshot_load_callback registered
    // in plugin_initialize(). It runs during chain plugin's startup, before on_sync(),
    // so that P2P syncs from the snapshot head block, not from genesis.

    // Note: --create-snapshot is handled via snapshot_create_callback registered
    // in plugin_initialize(). It runs during chain plugin's startup, after full DB load
    // (including replay), but before on_sync() — so P2P/validator never start.

    // Note: --sync-snapshot-from-trusted-peer is handled via snapshot_p2p_sync_callback
    // registered in plugin_initialize(). It runs during chain plugin's startup when
    // state is empty (head_block_num == 0), before on_sync().

    // If test-trusted-seeds is enabled, probe all trusted peers and exit.
    // This runs before the TCP server starts so we do not interfere with normal serving.
    if (my->test_trusted_seeds) {
        if (my->trusted_snapshot_peers.empty()) {
            std::cerr << "[test-trusted-seeds] No trusted-snapshot-peer entries configured. Exiting.\n";
            wlog("[test-trusted-seeds] No trusted-snapshot-peer entries configured.");
            appbase::app().quit();
            return;
        }
        my->test_all_trusted_peers();
        return;
    }

    // Start snapshot TCP server if enabled
    if (my->allow_snapshot_serving) {
        my->start_server();
    }

    // Stale snapshot detection: if we're in DLT mode with snapshot serving or
    // periodic snapshots enabled, check that the latest snapshot covers the
    // DLT block log start. If the snapshot is older than the log's first block
    // by more than one (snap_block + 1 < dlt_start_block), downloading nodes
    // would have a gap and fail to sync. When snap_block + 1 == dlt_start,
    // the snapshot and DLT log are contiguous (no gap).
    if (my->db._dlt_mode && !my->snapshot_dir.empty() &&
        (my->allow_snapshot_serving || my->snapshot_every_n_blocks > 0)) {
        uint32_t dlt_start = my->db.get_dlt_block_log().start_block_num();
        if (dlt_start > 0) {
            fc::path latest = my->find_latest_snapshot();
            uint32_t snap_block = 0;
            if (!latest.string().empty()) {
                // Parse block number from filename
                std::string filename = latest.filename().string();
                auto pos = filename.find("snapshot-block-");
                if (pos != std::string::npos) {
                    try {
                        std::string num_str = filename.substr(pos + 15);
                        auto dot_pos = num_str.find('.');
                        if (dot_pos != std::string::npos) num_str = num_str.substr(0, dot_pos);
                        snap_block = static_cast<uint32_t>(std::stoul(num_str));
                    } catch (...) {}
                }
            }

            if (snap_block + 1 < dlt_start) {
                wlog(CLOG_RED "STALE SNAPSHOT DETECTED: latest snapshot at block ${snap} "
                     "is older than DLT block log start at block ${dlt}. "
                     "Downloading nodes would have a sync gap (blocks ${gap_start}..${gap_end} missing). "
                     "A fresh snapshot will be created on the first synced block." CLOG_RESET,
                     ("snap", snap_block)("dlt", dlt_start)
                     ("gap_start", snap_block + 1)("gap_end", dlt_start - 1));
                std::cerr << "   WARNING: Stale snapshot (block " << snap_block
                          << ") < DLT start - 1 (block " << dlt_start - 1
                          << "). Fresh snapshot will be created.\n";
                my->needs_fresh_snapshot = true;
            }
        }
    }

    // If --snapshot-at-block or --snapshot-every-n-blocks is set, OR if stalled sync detection is enabled,
    // connect to applied_block signal
    if (my->snapshot_at_block > 0 || my->snapshot_every_n_blocks > 0 || my->enable_stalled_sync_detection || my->needs_fresh_snapshot) {
        my->applied_block_conn = my->db.applied_block.connect(
            [this](const graphene::protocol::signed_block& b) {
                my->on_applied_block(b);
            });
        if (my->snapshot_at_block > 0) {
            ilog("Will create snapshot at block ${b}", ("b", my->snapshot_at_block));
        }
        if (my->snapshot_every_n_blocks > 0) {
            ilog("Will create periodic snapshots every ${n} blocks", ("n", my->snapshot_every_n_blocks));
        }
    }

    // Pre-create the async snapshot thread so schedule_async_snapshot never
    // constructs an fc::thread (which calls p->wait(), yielding the calling
    // fiber) inside the on_applied_block → with_weak_read_lock callback.
    // On Windows this caused a multi-minute freeze / deadlock because the
    // fiber yield from within the read-lock callback prevented the P2P
    // thread from making progress.
    if (my->snapshot_at_block > 0 || my->snapshot_every_n_blocks > 0 || my->needs_fresh_snapshot ||
        (my->db._dlt_mode && !my->snapshot_dir.empty())) {
        my->snapshot_thread = std::make_unique<fc::thread>("async_snapshot");
    }

    // Start stalled sync detection if enabled (for DLT mode)
    if (my->enable_stalled_sync_detection && !my->trusted_snapshot_peers.empty()) {
        my->start_stalled_sync_detection();
    }

    // Listen for dlt_block_log reset events — create a fresh snapshot so other
    // DLT nodes can bootstrap from us (ignores snapshot-every-n-blocks, etc.)
    if (my->db._dlt_mode && !my->snapshot_dir.empty()) {
        my->dlt_reset_conn = my->db.dlt_block_log_was_reset.connect([this]() {
            // If the node is currently syncing (e.g. processing a large fork
            // switch), defer the snapshot to avoid lock contention.  The async
            // snapshot's Phase 1 read-lock would block concurrent push_block
            // write-locks, causing "Unable to acquire READ lock" timeouts on
            // the P2P thread and triggering infinite sync-restart loops.
            // Setting needs_fresh_snapshot lets on_applied_block() schedule
            // the snapshot once sync completes.
            bool is_syncing = false;
            try {
                auto& chain_plug = appbase::app().get_plugin<graphene::plugins::chain::plugin>();
                is_syncing = chain_plug.is_syncing();
            } catch (...) {}

            if (is_syncing) {
                ilog(CLOG_GREEN "dlt_block_log was reset during sync — deferring snapshot until sync completes" CLOG_RESET);
                my->needs_fresh_snapshot = true;
                return;
            }

            std::string dir = my->snapshot_dir;
            uint32_t head = my->db.head_block_num();
            fc::path output = fc::path(dir) / ("snapshot-block-" + std::to_string(head) + ".vizjson");

            ilog(CLOG_GREEN "dlt_block_log was reset — scheduling fresh snapshot for other nodes: ${p}" CLOG_RESET,
                 ("p", output.string()));

            // Reuse the async snapshot scheduling logic
            if (my->snapshot_in_progress.exchange(true)) {
                wlog("Snapshot already in progress, skipping post-reset snapshot");
                return;
            }
            // snapshot_thread is pre-created in plugin_startup()
            FC_ASSERT(my->snapshot_thread, "snapshot_thread must be pre-created in plugin_startup()");
            my->snapshot_future = my->snapshot_thread->async([this, output]() {
                struct flag_guard {
                    std::atomic<bool>& flag;
                    ~flag_guard() { flag = false; }
                };
                flag_guard guard{my->snapshot_in_progress};
                try {
                    my->create_snapshot(output);
                    my->cleanup_old_snapshots();
                } catch (const fc::exception& e) {
                    elog("Failed to create post-reset snapshot: ${e}", ("e", e.to_detail_string()));
                } catch (const std::exception& e) {
                    elog("Failed to create post-reset snapshot: ${e}", ("e", e.what()));
                } catch (...) {
                    elog("Failed to create post-reset snapshot: unknown exception");
                }
            }, "async_snapshot_dlt_reset");
        });
        ilog("Listening for dlt_block_log reset events to create fresh snapshots");
    }
}

void snapshot_plugin::plugin_shutdown() {
    ilog("snapshot plugin: shutdown");
    // Stop stalled sync detection before server to avoid callbacks during shutdown
    my->stop_stalled_sync_detection();
    my->stop_server();

    // Wait for the in-progress async snapshot to finish, then tear down the
    // thread.  The snapshot only reads the DB (Phase 1, under a read lock) and
    // then compresses + writes the file (Phase 2, holding no DB lock), so the
    // snapshot thread always makes progress and this wait completes promptly —
    // we simply let it finish writing before exiting.
    if (my->snapshot_thread) {
        try {
            if (my->snapshot_future.valid())
                my->snapshot_future.wait();
        } catch (...) {}
        my->snapshot_thread->quit();
        my->snapshot_thread.reset();
    }
}

std::string snapshot_plugin::get_snapshot_path() const {
    return my ? my->snapshot_path : std::string();
}

void snapshot_plugin::load_snapshot_from(const std::string& path) {
    FC_ASSERT(my, "Snapshot plugin not initialized");
    my->load_snapshot(fc::path(path));
}

void snapshot_plugin::create_snapshot_at(const std::string& path) {
    FC_ASSERT(my, "Snapshot plugin not initialized");
    my->create_snapshot(fc::path(path));
    // Note: create_snapshot() already calls update_snapshot_cache()
}

std::string snapshot_plugin::snapshot_directory() const {
    return my ? my->snapshot_dir : std::string();
}

namespace {

/// Parse the block number out of the standard `snapshot-block-<N>.vizjson` name.
/// Returns 0 for any other name (such files are still listable, just never "latest").
uint32_t snapshot_block_from_name(const std::string& filename) {
    const std::string marker = "snapshot-block-";
    const std::size_t pos = filename.find(marker);
    if (pos == std::string::npos) return 0;
    std::string num = filename.substr(pos + marker.size());
    const std::size_t dot = num.find('.');
    if (dot != std::string::npos) num = num.substr(0, dot);
    if (num.empty() || num.find_first_not_of("0123456789") != std::string::npos) return 0;
    try {
        const unsigned long v = std::stoul(num);
        return v > std::numeric_limits<uint32_t>::max() ? 0 : static_cast<uint32_t>(v);
    } catch (...) {
        return 0;
    }
}

} // namespace

std::vector<snapshot_file_info> snapshot_plugin::list_snapshots() const {
    std::vector<snapshot_file_info> out;
    if (!my) return out;
    const std::string dir = my->snapshot_dir;
    if (dir.empty() || !boost::filesystem::exists(dir) || !boost::filesystem::is_directory(dir)) {
        return out;
    }

    boost::filesystem::directory_iterator end_itr;
    for (boost::filesystem::directory_iterator itr(dir); itr != end_itr; ++itr) {
        boost::system::error_code ec;
        if (!boost::filesystem::is_regular_file(itr->status(ec)) || ec) continue;
        const std::string ext = itr->path().extension().string();
        if (ext != ".vizjson" && ext != ".json") continue;

        snapshot_file_info f;
        f.path = itr->path().string();
        f.name = itr->path().filename().string();
        f.block_num = snapshot_block_from_name(f.name);
        f.size_bytes = boost::filesystem::file_size(itr->path(), ec);
        if (ec) f.size_bytes = 0;
        f.modified = static_cast<uint32_t>(boost::filesystem::last_write_time(itr->path(), ec));
        if (ec) f.modified = 0;
        out.push_back(std::move(f));
    }

    std::sort(out.begin(), out.end(), [](const snapshot_file_info& a, const snapshot_file_info& b) {
        if (a.block_num != b.block_num) return a.block_num > b.block_num;
        return a.name > b.name;
    });
    return out;
}

std::string snapshot_plugin::latest_snapshot_path() const {
    if (!my) return std::string();
    return my->find_latest_snapshot().string();
}

std::string snapshot_plugin::request_snapshot_creation(std::string& path) {
    path.clear();
    if (!my) return "unavailable";
    if (my->_restore_in_progress.load(std::memory_order_acquire)) return "busy";

    uint32_t head = 0;
    {
        auto &chain = appbase::app().get_plugin<graphene::plugins::chain::plugin>();
        auto recovery_guard = chain.try_lock_recovery();
        if (!recovery_guard.owns_lock() || chain.is_recovering()) return "busy";
        head = my->db.with_weak_read_lock([&]() { return my->db.head_block_num(); });
    }
    if (head == 0) return "empty";

    const fc::path output = fc::path(my->snapshot_dir) /
        ("snapshot-block-" + std::to_string(head) + ".vizjson");
    path = output.string();

    boost::system::error_code ec;
    if (boost::filesystem::exists(output, ec) && !ec) return "exists";

    if (my->snapshot_in_progress.exchange(true)) return "busy";

    // Pause P2P before the async task takes its strong read lock: otherwise a block
    // pushed between now and then can starve the snapshot lock, and a long snapshot
    // can stall block production. On this path the caller is the admin listener
    // thread, so pause through the p2p thread and wait for it to take effect.
    graphene::plugins::p2p::p2p_plugin* p2p_plug = nullptr;
    bool p2p_paused = false;
    try {
        p2p_plug = appbase::app().find_plugin<graphene::plugins::p2p::p2p_plugin>();
        if (p2p_plug && p2p_plug->get_state() == appbase::abstract_plugin::started) {
            p2p_plug->pause_block_processing_sync();
            p2p_paused = true;
        }
    } catch (...) {
        p2p_plug = nullptr;
        p2p_paused = false;
    }

    auto resume_paused_p2p = [&]() {
        if (p2p_paused && p2p_plug &&
            p2p_plug->get_state() == appbase::abstract_plugin::started) {
            try { p2p_plug->resume_block_processing(); } catch (...) {}
        }
        p2p_paused = false;
    };

    ilog(CLOG_GREEN "Admin request: scheduling snapshot at ${p}" CLOG_RESET, ("p", path));
    try {
        if (!my->snapshot_thread) my->snapshot_thread = std::make_unique<fc::thread>("async_snapshot");
        my->snapshot_future = my->snapshot_thread->async([this, output, p2p_plug, p2p_paused]() {
            struct flag_guard {
                std::atomic<bool>& flag;
                ~flag_guard() { flag.store(false, std::memory_order_release); }
            } guard{my->snapshot_in_progress};

            bool p2p_resumed = false;
            auto resume_p2p = [&]() {
                if (p2p_resumed) return;
                if (p2p_paused && p2p_plug && p2p_plug->get_state() == appbase::abstract_plugin::started) {
                    try { p2p_plug->resume_block_processing(); } catch (...) {}
                }
                p2p_resumed = true;
            };

            try {
                // Resume as soon as the DB read lock is released (before compression), so
                // block production is not held up by file I/O.
                my->create_snapshot(output, resume_p2p);
                my->cleanup_old_snapshots();
                ilog(CLOG_GREEN "Admin-requested snapshot written: ${p}" CLOG_RESET, ("p", output.string()));
            } catch (const fc::exception& e) {
                elog("Admin-requested snapshot failed: ${e}", ("e", e.to_detail_string()));
                resume_p2p();
            } catch (const std::exception& e) {
                elog("Admin-requested snapshot failed: ${e}", ("e", e.what()));
                resume_p2p();
            } catch (...) {
                elog("Admin-requested snapshot failed: unknown exception");
                resume_p2p();
            }
        }, "async_snapshot_admin");
    } catch (const fc::exception& e) {
        elog("Admin-requested snapshot could not be scheduled: ${e}", ("e", e.to_detail_string()));
        my->snapshot_in_progress.store(false, std::memory_order_release);
        resume_paused_p2p();
        return "unavailable";
    } catch (...) {
        elog("Admin-requested snapshot could not be scheduled: unknown exception");
        my->snapshot_in_progress.store(false, std::memory_order_release);
        resume_paused_p2p();
        return "unavailable";
    }
    return "started";
}

bool snapshot_plugin::restore_snapshot_now(const std::string& path, std::string& error) {
    if (!my) {
        error = "snapshot plugin not initialized";
        return false;
    }

    std::string target = path;
    if (target.empty()) target = my->find_latest_snapshot().string();
    if (target.empty()) {
        error = "no snapshots found in " + my->snapshot_dir;
        return false;
    }
    boost::system::error_code ec;
    if (!boost::filesystem::exists(target, ec) || ec ||
        !boost::filesystem::is_regular_file(target, ec) || ec) {
        error = "snapshot file not found: " + target;
        return false;
    }

    if (my->_restore_in_progress.exchange(true)) {
        error = "a snapshot restore is already in progress";
        return false;
    }
    if (my->snapshot_in_progress.load(std::memory_order_acquire)) {
        my->_restore_in_progress.store(false, std::memory_order_release);
        error = "a snapshot creation is in progress; retry when it finishes";
        return false;
    }
    if (my->_snapshot_reloading.load(std::memory_order_acquire)) {
        my->_restore_in_progress.store(false, std::memory_order_release);
        error = "a snapshot reload is already in progress";
        return false;
    }
    my->_snapshot_reloading.store(true, std::memory_order_release);
    ilog(CLOG_YELLOW "Admin request: restoring from snapshot ${p}" CLOG_RESET, ("p", target));
    try {
        if (!my->snapshot_thread) my->snapshot_thread = std::make_unique<fc::thread>("async_snapshot");
        my->snapshot_future = my->snapshot_thread->async([this, target]() {
            std::string err;
            bool ok = false;
            try {
                auto& chain_plug = appbase::app().get_plugin<graphene::plugins::chain::plugin>();
                ok = chain_plug.restore_from_snapshot(target, err);
            } catch (const fc::exception& e) {
                err = e.to_detail_string();
            } catch (const std::exception& e) {
                err = e.what();
            } catch (...) {
                err = "unknown exception";
            }
            if (ok) {
                ilog(CLOG_GREEN "Admin-requested restore complete: ${p}" CLOG_RESET, ("p", target));
            } else {
                elog(CLOG_RED "Admin-requested restore failed: ${e}" CLOG_RESET, ("e", err));
            }
            my->_snapshot_reloading.store(false, std::memory_order_release);
            my->_restore_in_progress.store(false, std::memory_order_release);
        }, "async_snapshot_restore");
    } catch (const fc::exception& e) {
        error = "could not schedule restore: " + e.to_detail_string();
        my->_snapshot_reloading.store(false, std::memory_order_release);
        my->_restore_in_progress.store(false, std::memory_order_release);
        return false;
    } catch (...) {
        error = "could not schedule restore: unknown exception";
        my->_snapshot_reloading.store(false, std::memory_order_release);
        my->_restore_in_progress.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

bool snapshot_plugin::is_restoring() const {
    return my && my->_restore_in_progress.load(std::memory_order_acquire);
}

bool snapshot_plugin::request_forced_recovery() {
    if (!my) {
        elog("Forced snapshot recovery refused: snapshot plugin not initialized");
        return false;
    }
    if (my->trusted_snapshot_peers.empty()) {
        // Without peers there is nothing to download, and our own snapshots are behind our
        // head by construction — importing one only replays dlt_block_log back into the same
        // state. Say so instead of returning a false "recovery started".
        elog("Forced snapshot recovery refused: no trusted snapshot peers configured");
        return false;
    }
    if (my->_restore_in_progress.load(std::memory_order_acquire) ||
        my->_snapshot_reloading.load(std::memory_order_acquire) ||
        my->snapshot_in_progress.load(std::memory_order_acquire)) {
        wlog("Forced snapshot recovery deferred: another snapshot operation is in progress");
        return false;
    }
    my->forced_recovery_requested.store(true, std::memory_order_release);
    // Start the check thread even when --enable-stalled-sync-detection is off: on the nodes
    // that need this (emergency consensus, stalled-sync detection disabled) it does not exist
    // otherwise. Idempotent — returns immediately when the check is already running.
    my->start_stalled_sync_detection();
    ilog(CLOG_YELLOW "Forced snapshot recovery requested: downloading a fresh snapshot from "
         "trusted peers instead of waiting for the stalled-sync timeout" CLOG_RESET);
    return true;
}

const std::vector<std::string>& snapshot_plugin::get_trusted_snapshot_peers() const {
    static const std::vector<std::string> empty;
    return my ? my->trusted_snapshot_peers : empty;
}

bool snapshot_plugin::is_snapshot_in_progress() const {
    if (!my) return false;
    return my->snapshot_in_progress.load(std::memory_order_relaxed);
}

bool snapshot_plugin::is_snapshot_reloading() const {
    if (!my) return false;
    return my->_snapshot_reloading.load(std::memory_order_acquire);
}

} } } // graphene::plugins::snapshot
