// HF16 fixture shared by the scenarios that build sibling and QC-less heads directly: one producer
// node brought to HF14 on the testnet genesis, a rival replaying its chain, HF16 switched on.
// Needs BUILD_TESTNET and CHAIN_TESTNET_VALIDATORS 4 or 21 (see the comments in key_for).
#pragma once
#include <boost/test/unit_test.hpp>
#include "simulated_node.hpp"
#include "genesis_factory.hpp"
#include "virtual_clock.hpp"
#include <graphene/chain/account_object.hpp>
#include <graphene/chain/chain_objects.hpp>
#include <graphene/chain/emergency_exit.hpp>
#include <graphene/chain/fork_database.hpp>
#include <graphene/chain/validator_objects.hpp>
#include <graphene/protocol/block_vote.hpp>
#include <graphene/protocol/chain_operations.hpp>
#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#ifdef BUILD_TESTNET
#include <graphene/protocol/config_testnet.hpp>

namespace consensus_sim { namespace hf16 {
using namespace graphene::chain;
using namespace graphene::protocol;

using keys_type = std::map<account_name_type, fc::ecc::private_key>;

inline std::set<account_name_type> scheduled(database& db) {
    const auto& s = db.get_validator_schedule_object();
    std::set<account_name_type> out;
    for (int i = 0; i < s.num_scheduled_validators; i += CHAIN_BLOCK_VALIDATOR_REPEAT)
        out.insert(s.current_shuffled_validators[i]);
    return out;
}

inline const fc::ecc::private_key& key_for(const genesis_params& gp, const keys_type& keys,
                                    const account_name_type& v) {
    const auto it = keys.find(v);
    if (it != keys.end()) return it->second;
    // Testnet genesis with -DCHAIN_TESTNET_VALIDATORS=N creates viz, viz1..viz(N-1), all scheduled
    // with the SAME initiator signing key (database.cpp init_genesis). That is the schedule this
    // fixture runs on: no registration needed, and the quorum is the real one for the build
    // (15 of 21 locally, 3 of 4 in CI).
    const std::string name(v);
    if (name == "viz" || name.compare(0, 3, "viz") == 0) return gp.initiator_key;
    if (v == gp.genesis_witness_name) return gp.genesis_witness_key;
    BOOST_REQUIRE_MESSAGE(false, "PREMISE: no private key for scheduled validator " << name);
    return gp.initiator_key;
}

inline signed_transaction sign_ops(const std::vector<operation>& ops,
                            const fc::ecc::private_key& key, const simulated_node& node) {
    signed_transaction tx;
    tx.set_reference_block(node.head_block_id());
    tx.set_expiration(node.head_block_time() + fc::seconds(60));
    for (const auto& op : ops) tx.operations.emplace_back(op);
    tx.sign(key, node.chain_id());
    return tx;
}

// The harness has no p2p: the scheduled validators vote for head directly (same helper the other
// HF16 scenarios use). Kept separate from production here, because the fixture needs a block that
// deliberately carries NO QC.
inline void vote_for_head(simulated_node& n, const genesis_params& gp, const keys_type& keys) {
    auto& db = n.db();
    if (!db.has_hardfork(CHAIN_HARDFORK_16) || db.head_block_num() == 0 || db.get_block_qc(db.head_block_num()))
        return;
    const auto head = db.fetch_block_by_id(db.head_block_id());
    if (!head.valid()) return;
    const uint32_t round = db.round_of(head->timestamp);
    const auto digest = block_vote_digest(db.get_chain_id(), head->block_num(), head->id(), round);
    const auto voters = scheduled(db);
    for (const auto& v : voters) {
        if (v == head->validator) continue;
        db.push_block_vote(head->block_num(), head->id(), round, v, key_for(gp, keys, v).sign_compact(digest));
    }
}

// Voting happens BEFORE production, because HF16 refuses to hand the turn over without a QC of the
// parent (database.cpp: "No QC for head ... cannot hand over the turn"). The block that comes out is
// certified ONLY if someone then votes for it — which is exactly the freedom this fixture uses.
inline signed_block produce(simulated_node& n, const genesis_params& gp, const keys_type& keys,
                     fc::time_point_sec& when) {
    vote_for_head(n, gp, keys);
    when += fc::seconds(n.db().block_interval());
    const auto v = n.db().get_scheduled_validator(n.db().get_slot_at_time(when));
    const auto& key = key_for(gp, keys, v);
    return n.produce_block(v, key, when);
}

inline bool bring_to_hf14(simulated_node& node, const genesis_params& gp, const keys_type& keys,
                   fc::time_point_sec& when) {
    try {
        produce(node, gp, keys, when);
        const share_type bal = node.db().get_account(gp.initiator_name).balance.amount;
        transfer_to_vesting_operation tv;
        tv.from = gp.initiator_name; tv.to = gp.initiator_name;
        tv.amount = asset(share_type(bal.value / 2), TOKEN_SYMBOL);
        validator_update_operation vu;
        vu.owner = gp.initiator_name; vu.url = "viz";
        vu.block_signing_key = gp.initiator_key.get_public_key();
        account_validator_vote_operation vv;
        vv.account = gp.initiator_name; vv.validator = gp.initiator_name; vv.approve = true;
        node.push_pending_transaction(sign_ops({tv, vu, vv}, gp.initiator_key, node));
        for (int i = 0; i < 300 && !node.db().has_hardfork(CHAIN_HARDFORK_14); ++i)
            produce(node, gp, keys, when);
    } catch (const std::exception& e) {
        BOOST_TEST_MESSAGE(std::string("could not reach HF14 (harness/genesis limit): ") + e.what());
    }
    return node.db().has_hardfork(CHAIN_HARDFORK_14);
}

inline void replay_to(simulated_node& from, simulated_node& to) {
    for (const auto& block : from.canonical_blocks_from(1)) to.receive_block(block);
    BOOST_REQUIRE_MESSAGE(to.head_block_id() == from.head_block_id(),
                          "PREMISE: follower did not replay the producer's chain");
}

inline void push_quorum_votes(simulated_node& n, const genesis_params& gp, const keys_type& keys,
                       const signed_block& target, uint32_t limit) {
    auto& db = n.db();
    const uint32_t round = db.round_of(target.timestamp);
    const auto digest = block_vote_digest(db.get_chain_id(), target.block_num(), target.id(), round);
    uint32_t pushed = 0;
    // The producer may vote for its own block: verify_block_vote() only checks that the voter is
    // scheduled and the signature matches (database.cpp:7368) - there is no self-vote ban. That
    // matters on small schedules: with four identities and quorum three, excluding the producer
    // would leave two voters and make a real QC unreachable (measured in CI: 2 != 3).
    for (const auto& v : scheduled(db)) {
        if (pushed >= limit) break;
        BOOST_REQUIRE_MESSAGE(db.push_block_vote(target.block_num(), target.id(), round, v,
                                                 key_for(gp, keys, v).sign_compact(digest)),
                              "PREMISE: quorum vote was refused");
        ++pushed;
    }
    BOOST_REQUIRE_EQUAL(pushed, limit);
}

inline fc::time_point_sec fixture_start() {
    fc::time_point_sec start(fc::time_point::now());
    if (fc::time_point_sec(CHAIN_HARDFORK_14_TIME) > start) start = fc::time_point_sec(CHAIN_HARDFORK_14_TIME);
    return start + fc::seconds(CHAIN_BLOCK_INTERVAL);
}

struct fixture {
    genesis_params gp;
    keys_type keys;
    fc::time_point_sec when;
    virtual_clock clk;
    std::unique_ptr<simulated_node> a, b;

    explicit fixture(uint64_t seed)
        : gp(make_genesis_params(seed, 4)),
          when(fixture_start() - fc::seconds(CHAIN_BLOCK_INTERVAL)),
          clk(fixture_start()) {
        a = std::make_unique<simulated_node>("sibling-producer", gp, clk);
        keys[gp.initiator_name] = gp.initiator_key;
        BOOST_REQUIRE_MESSAGE(bring_to_hf14(*a, gp, keys, when), "PREMISE: HF14 not reached");
        b = std::make_unique<simulated_node>("sibling-rival", gp, clk);
        replay_to(*a, *b);
        a->db().set_hardfork(CHAIN_HARDFORK_16, true);
        b->db().set_hardfork(CHAIN_HARDFORK_16, true);
    }

    // X on `a` (nothing votes for it afterwards, so no QC names it), Y on `b` at the same height
    // and parent. Both producers first certify the shared parent H — that is what lets them produce.
    std::pair<signed_block, signed_block> sibling_pair() {
        auto x = produce(*a, gp, keys, when);
        fc::time_point_sec when_b = x.timestamp;
        auto y = produce(*b, gp, keys, when_b);
        when = when_b;                      // the shared clock moved with B; keep the fixture in step
        BOOST_REQUIRE_EQUAL(x.block_num(), y.block_num());
        BOOST_REQUIRE(x.previous == y.previous);
        BOOST_REQUIRE(x.id() != y.id());
        BOOST_REQUIRE(a->head_block_id() == x.id());
        // Y must reach the producer's fork_db without displacing the equal-length head. The
        // outcome code is NOT the assertion here: push_block returns false for a block that is
        // stored but not applied, and receive_block() labels every false as rejected_duplicate.
        // The fact that matters is in fork_db itself.
        const auto outcome = a->receive_block(y);
        BOOST_TEST_MESSAGE("sibling delivery outcome=" << static_cast<int>(outcome));
        const auto sib = a->db().get_fork_db().fetch_block(y.id());
        BOOST_REQUIRE_MESSAGE(sib && !sib->invalid, "PREMISE: sibling was not stored in fork_db");
        BOOST_REQUIRE_MESSAGE(a->head_block_id() == x.id(),
                              "PREMISE: receiving an equal-length sibling moved the head");
        return {x, y};
    }
};

}} // namespace consensus_sim::hf16
#endif
