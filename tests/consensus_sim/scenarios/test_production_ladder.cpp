// Behavioural coverage for the validator plugin's HF16 production ladder and participation gate
// (#259). Both live in plugins/validator/.../production_ladder.hpp as free functions over the
// database, so the scenarios below run the code vizd runs, with time passed in: no plugin, no p2p,
// no wall clock. Every November stall the ladder was patched for gets one case here, and
// tests/consensus_sim/ladder_mutation_check.py proves each case fails on the pre-fix logic.
//
// Needs BUILD_TESTNET and CHAIN_TESTNET_VALIDATORS 4 or 21 (the fixture's quorum premise).
#include <boost/test/unit_test.hpp>
#include "hf16_sibling_fixture.hpp"
#include <graphene/plugins/validator/production_ladder.hpp>

#ifdef BUILD_TESTNET

using namespace consensus_sim;
using namespace consensus_sim::hf16;
using graphene::plugins::validator_plugin::hf16_block_plan;
using graphene::plugins::validator_plugin::ladder_step;
using graphene::plugins::validator_plugin::plan_hf16_block;
using graphene::plugins::validator_plugin::participation_gate_blocks;

namespace {

uint32_t quorum_of(database& db) {
    return database::block_qc_quorum(uint32_t(scheduled(db).size()));
}

// Two blocks past head: P, certified by a full quorum (vote_for_head skips the producer, which on
// four identities leaves two votes for a quorum of three), and X on it, carrying QC(P), which
// nobody votes for. Returns X, the QC-less head.
signed_block uncertified_head(fixture& f) {
    const auto p = produce(*f.a, f.gp, f.keys, f.when);
    push_quorum_votes(*f.a, f.gp, f.keys, p, quorum_of(f.a->db()));
    return produce(*f.a, f.gp, f.keys, f.when);
}

struct slot_plan {
    hf16_block_plan plan;
    fc::time_point_sec scheduled_time;
    account_name_type producer;
};

// The ladder for the slot `slots_ahead` after head, asked `into_slot` past the slot's start.
slot_plan plan_at(simulated_node& n, uint32_t slots_ahead, fc::microseconds into_slot) {
    auto& db = n.db();
    slot_plan r;
    r.scheduled_time = db.get_slot_time(slots_ahead);
    r.producer = db.get_scheduled_validator(slots_ahead);
    uint32_t diag_head = 0;
    std::string diag_why;
    r.plan = plan_hf16_block(db, r.producer, r.scheduled_time, fc::time_point(r.scheduled_time) + into_slot,
                             slots_ahead, diag_head, diag_why);
    return r;
}

// What the plugin does with a `produce` plan; the chain must accept the block it builds.
signed_block build(fixture& f, simulated_node& n, const slot_plan& s) {
    signed_block b;
    BOOST_REQUIRE_NO_THROW(b = n.db().generate_block(s.scheduled_time, s.producer, key_for(f.gp, f.keys, s.producer),
                                                     database::skip_nothing, s.plan.skip_tc, s.plan.late_qc,
                                                     s.plan.skip_tc_v2));
    if (f.when < s.scheduled_time) f.when = s.scheduled_time;
    return b;
}

void require_no_certificates(const hf16_block_plan& p) {
    BOOST_CHECK(!p.skip_tc.valid());
    BOOST_CHECK(!p.skip_tc_v2.valid());
    BOOST_CHECK(!p.late_qc.valid());
}

const fc::microseconds ms(int64_t n) { return fc::milliseconds(n); }

// One timeout vote per scheduled validator for `round`, each claiming QC `high_qc_round` (of
// `high_qc_block` from HF18): a full quorum, so a TC for `round` forms.
void timeout_quorum(fixture& f, simulated_node& n, uint32_t round, uint32_t high_qc_round,
                    const block_id_type& high_qc_block, bool hf18) {
    auto& db = n.db();
    const auto d = hf18 ? block_timeout_digest_v2(db.get_chain_id(), round, high_qc_round, high_qc_block)
                        : block_timeout_digest(db.get_chain_id(), round, high_qc_round);
    for (const auto& v : scheduled(db)) {
        const auto sig = key_for(f.gp, f.keys, v).sign_compact(d);
        BOOST_REQUIRE_MESSAGE(hf18 ? db.push_timeout_vote_v2(round, high_qc_round, high_qc_block, v, sig)
                                   : db.push_timeout_vote(round, high_qc_round, v, sig),
                              "PREMISE: timeout vote refused");
    }
}

// The QC a block carries for its parent (extension 3), if any.
fc::optional<block_qc_certificate> carried_qc(const signed_block& b) {
    fc::optional<block_qc_certificate> r;
    for (const auto& e : b.extensions)
        if (e.which() == 3) r = e.get<block_qc_certificate>();
    return r;
}

} // namespace

BOOST_AUTO_TEST_SUITE(production_ladder_suite)

BOOST_AUTO_TEST_CASE(certified_head_produces_with_parent_qc) {
    fixture f(0x1ADD1u);
    auto& db = f.a->db();
    const auto x = uncertified_head(f);
    push_quorum_votes(*f.a, f.gp, f.keys, x, quorum_of(db));
    BOOST_REQUIRE_MESSAGE(db.get_block_qc(x.block_num()).valid(), "PREMISE: X is not certified");

    const auto s = plan_at(*f.a, 1, ms(0));
    BOOST_CHECK(s.plan.produce);
    BOOST_CHECK(s.plan.step == ladder_step::parent_qc);
    require_no_certificates(s.plan);
    BOOST_CHECK(db.head_block_id() == x.id());
    build(f, *f.a, s);
}

BOOST_AUTO_TEST_CASE(uncertified_head_waits_inside_the_slot) {
    fixture f(0x1ADD2u);
    auto& db = f.a->db();
    const auto x = uncertified_head(f);
    for (const auto into : {ms(0), ms(399)}) {
        const auto s = plan_at(*f.a, 1, into);
        BOOST_CHECK(!s.plan.produce);
        BOOST_CHECK(s.plan.step == ladder_step::wait_for_qc);
        BOOST_CHECK(db.head_block_id() == x.id());
    }
}

BOOST_AUTO_TEST_CASE(late_qc_carries_the_grandparent_qc_at_the_end_of_the_slot) {
    fixture f(0x1ADD3u);
    auto& db = f.a->db();
    const auto x = uncertified_head(f);
    BOOST_REQUIRE_MESSAGE(db.round_of(x.timestamp) == db.round_of(db.get_slot_time(1)) - 1,
                          "PREMISE: X's round does not run on into the next slot");
    const auto s = plan_at(*f.a, 1, ms(400));
    BOOST_CHECK(s.plan.produce);
    BOOST_CHECK(s.plan.step == ladder_step::late_qc);
    BOOST_REQUIRE(s.plan.late_qc.valid());
    BOOST_CHECK(s.plan.late_qc->block_id == x.previous);
    BOOST_CHECK(db.head_block_id() == x.id());
    build(f, *f.a, s);
}

BOOST_AUTO_TEST_CASE(unstick_after_the_timeout_of_chain_silence) {
    fixture f(0x1ADD4u);
    auto& db = f.a->db();
    const auto x = uncertified_head(f);
    const uint32_t interval = db.block_interval();
    const uint32_t unstick = (CHAIN_EMERGENCY_UNSTICK_TIMEOUT_SEC + interval - 1) / interval;

    const auto early = plan_at(*f.a, unstick - 1, ms(0));
    BOOST_CHECK(!early.plan.produce);
    BOOST_CHECK(early.plan.step == ladder_step::wait_for_qc);

    const auto s = plan_at(*f.a, unstick, ms(0));
    BOOST_CHECK(s.plan.produce);
    BOOST_CHECK(s.plan.step == ladder_step::unstick);
    require_no_certificates(s.plan);
    BOOST_CHECK(db.head_block_id() == x.id());
    build(f, *f.a, s);
}

BOOST_AUTO_TEST_CASE(pre_hf16_chain_produces_without_certificates) {
    fixture f(0x1ADD5u);
    // The fixture switches HF16 on for both its nodes: build a plain HF14 node next to them.
    simulated_node pre("pre-hf16", f.gp, f.clk);
    fc::time_point_sec when = fixture_start() - fc::seconds(CHAIN_BLOCK_INTERVAL);
    keys_type keys{{f.gp.initiator_name, f.gp.initiator_key}};
    BOOST_REQUIRE_MESSAGE(bring_to_hf14(pre, f.gp, keys, when), "PREMISE: HF14 not reached");
    BOOST_REQUIRE_MESSAGE(!pre.db().has_hardfork(CHAIN_HARDFORK_16), "PREMISE: HF16 already active");
    const auto head = pre.head_block_id();

    const auto s = plan_at(pre, 1, ms(0));
    BOOST_CHECK(s.plan.produce);
    BOOST_CHECK(s.plan.step == ladder_step::parent_qc);
    require_no_certificates(s.plan);
    BOOST_CHECK(pre.head_block_id() == head);
    BOOST_REQUIRE_NO_THROW(pre.db().generate_block(s.scheduled_time, s.producer, key_for(f.gp, keys, s.producer),
                                                   database::skip_nothing, s.plan.skip_tc, s.plan.late_qc,
                                                   s.plan.skip_tc_v2));
}

// Mainnet 01.11.2026: timeouts piled up on rounds long before our own, and the ladder looked only
// for TC(own_round - 1), which never formed. A TC anywhere in the window must do.
void tc_pileup(bool hf18, uint64_t seed) {
    fixture f(seed);
    auto& db = f.a->db();
    if (hf18) f.a->db().set_hardfork(CHAIN_HARDFORK_18, true);
    const auto x = uncertified_head(f);
    const auto qc = carried_qc(x);
    BOOST_REQUIRE_MESSAGE(qc.valid() && qc->block_id == x.previous, "PREMISE: X does not carry QC of its parent");
    const uint32_t r = db.round_of(x.timestamp);
    timeout_quorum(f, *f.a, r + 1, qc->round, qc->block_id, hf18);
    const uint32_t ahead = 10;
    BOOST_REQUIRE_MESSAGE(ahead * db.block_interval() < CHAIN_EMERGENCY_UNSTICK_TIMEOUT_SEC,
                          "PREMISE: the slot is late enough for the unstick rule");

    const auto s = plan_at(*f.a, ahead, ms(0));
    BOOST_CHECK(s.plan.produce);
    BOOST_CHECK(s.plan.step == ladder_step::tc_skip);
    BOOST_CHECK(db.head_block_id() == x.previous);
    BOOST_CHECK(!s.plan.late_qc.valid());
    if (hf18) {
        BOOST_REQUIRE(s.plan.skip_tc_v2.valid());
        BOOST_CHECK(!s.plan.skip_tc.valid());
        BOOST_CHECK_EQUAL(s.plan.skip_tc_v2->round, r + 1);
    } else {
        BOOST_REQUIRE(s.plan.skip_tc.valid());
        BOOST_CHECK(!s.plan.skip_tc_v2.valid());
        BOOST_CHECK_EQUAL(s.plan.skip_tc->round, r + 1);
    }
    BOOST_CHECK_NE(r + 1, db.round_of(s.scheduled_time) - 1);
    const auto b = build(f, *f.a, s);
    BOOST_CHECK_EQUAL(b.block_num(), x.block_num());
}

BOOST_AUTO_TEST_CASE(tc_pileup_skips_the_head_with_an_old_tc) { tc_pileup(false, 0x1ADE1u); }
BOOST_AUTO_TEST_CASE(tc_pileup_skips_the_head_with_an_old_tc_v2) { tc_pileup(true, 0x1ADE2u); }

// #262/#326: head has no undo session under it (a restart leaves it so), and pop_block() cannot
// revert it. The TC rebuild must then give the slot up and leave everything where it was, however
// often it is asked: the db and fork_db heads together on X, and X's transaction not queued for
// re-application once per attempt. tc_pileup above is the same setup with the session in place:
// there the pop works and the rebuild goes ahead.
BOOST_AUTO_TEST_CASE(tc_rebuild_gives_the_slot_up_while_head_cannot_be_popped) {
    fixture f(0x1ADE5u);
    auto& db = f.a->db();
    const auto p = produce(*f.a, f.gp, f.keys, f.when);
    push_quorum_votes(*f.a, f.gp, f.keys, p, quorum_of(db));
    transfer_to_vesting_operation tv;
    tv.from = f.gp.initiator_name; tv.to = f.gp.initiator_name;
    tv.amount = asset(1000, TOKEN_SYMBOL);
    f.a->push_pending_transaction(sign_ops({tv}, f.gp.initiator_key, *f.a));
    const auto x = produce(*f.a, f.gp, f.keys, f.when);
    BOOST_REQUIRE_MESSAGE(x.transactions.size() == 1, "PREMISE: X does not carry the transaction");
    const auto qc = carried_qc(x);
    BOOST_REQUIRE_MESSAGE(qc.valid() && qc->block_id == x.previous, "PREMISE: X does not carry QC of its parent");
    timeout_quorum(f, *f.a, db.round_of(x.timestamp) + 1, qc->round, qc->block_id, false);

    db.commit(db.revision());
    const auto popped_tx = db._popped_tx.size();

    for (const uint32_t ahead : {10u, 11u, 12u}) {
        const auto s = plan_at(*f.a, ahead, ms(0));
        BOOST_CHECK(!s.plan.produce);
        BOOST_CHECK(s.plan.step == ladder_step::retry);
        require_no_certificates(s.plan);
        BOOST_CHECK(db.head_block_id() == x.id());
        BOOST_REQUIRE(db.get_fork_db().head());
        BOOST_CHECK(db.get_fork_db().head()->id == x.id());
        BOOST_CHECK_EQUAL(db._popped_tx.size(), popped_tx);
    }
}

// A late-QC head L carries QC of its grandparent P; L's parent A has no QC and never will. After a
// TC the proposal extends P itself (Jolteon: extend the high QC), so the ladder pops L and A.
BOOST_AUTO_TEST_CASE(tc_skip_of_a_late_qc_head_rebuilds_on_the_certified_block) {
    fixture f(0x1ADE3u);
    auto& db = f.a->db();
    const auto a = uncertified_head(f);
    const auto p_id = a.previous;
    const auto late = plan_at(*f.a, 1, ms(400));
    BOOST_REQUIRE_MESSAGE(late.plan.step == ladder_step::late_qc, "PREMISE: no late-QC block on A");
    const auto l = build(f, *f.a, late);
    const auto qc = carried_qc(l);
    BOOST_REQUIRE_MESSAGE(qc.valid() && qc->block_id == p_id, "PREMISE: L does not carry QC of P");
    timeout_quorum(f, *f.a, db.round_of(l.timestamp) + 1, qc->round, p_id, false);

    const auto s = plan_at(*f.a, 3, ms(0));
    BOOST_CHECK(s.plan.produce);
    BOOST_CHECK(s.plan.step == ladder_step::tc_skip);
    BOOST_CHECK(db.head_block_id() == p_id);
    build(f, *f.a, s);
}

// Mainnet 05.11.2026: a sibling of the QC-less head held a QC, producers took the TC path and
// built one more QC-less sibling every slot. The certified sibling must be taken first.
BOOST_AUTO_TEST_CASE(certified_sibling_is_taken_before_any_rebuild) {
    fixture f(0x1ADE4u);
    auto& db = f.a->db();
    auto [x, y] = f.sibling_pair();
    // The QC reaches `a` as a certificate only (remember_block_qc: the path of a QC carried in a
    // block header), not as votes: with the votes in a's tally the vote-count convergence would
    // take Y too, and this case could not tell the certified-sibling rule apart from it.
    BOOST_REQUIRE(f.b->head_block_id() == y.id());
    push_quorum_votes(*f.b, f.gp, f.keys, y, quorum_of(f.b->db()));
    const auto qc = f.b->db().get_block_qc(y.block_num());
    BOOST_REQUIRE_MESSAGE(qc.valid() && qc->block_id == y.id(), "PREMISE: no QC for Y on b");
    block_qc_certificate cert;
    cert.block_num = qc->block_num; cert.block_id = qc->block_id; cert.round = qc->round;
    for (const auto& sv : qc->signatures) cert.signatures.emplace(sv.first, sv.second);
    db.remember_block_qc(cert);
    const auto held = db.get_block_qc(y.block_num());
    BOOST_REQUIRE_MESSAGE(held.valid() && held->block_id == y.id(), "PREMISE: a does not hold Y's QC");
    BOOST_REQUIRE_MESSAGE(!db.canonical_sibling_id().valid(), "PREMISE: vote-count convergence would pick Y");
    BOOST_REQUIRE_MESSAGE(db.head_block_id() == x.id(), "PREMISE: head moved before the ladder ran");
    // Two slots: Y is one slot after X, so the slot after X is Y's own.
    const auto s = plan_at(*f.a, 2, ms(0));
    BOOST_CHECK(s.plan.produce);
    BOOST_CHECK(s.plan.step == ladder_step::parent_qc);
    BOOST_CHECK(!s.plan.skip_tc.valid());
    BOOST_CHECK(!s.plan.skip_tc_v2.valid());
    BOOST_CHECK(db.head_block_id() == y.id());
    build(f, *f.a, s);
}

// Mainnet 02.11.2026 21:47: one unstick block, then 31 min of silence, because the 128-slot
// participation window stays under 33% for minutes after any stall. A QC on the branch, or the
// unstick rule itself, proves a live quorum and must let production through.
namespace {
struct stalled {
    fixture f;
    signed_block u;
    explicit stalled(uint64_t seed) : f(seed) {
        uncertified_head(f);
        const auto s = plan_at(*f.a, 100, ms(0));
        BOOST_REQUIRE_MESSAGE(s.plan.step == ladder_step::unstick, "PREMISE: no unstick plan 100 slots on");
        u = build(f, *f.a, s);
        BOOST_REQUIRE_MESSAGE(f.a->db().validator_participation_rate() < 33 * CHAIN_1_PERCENT,
                              "PREMISE: participation is not low after the stall");
    }
    bool gate(fc::time_point_sec now, uint32_t& flags) {
        fc::mutable_variant_object capture;
        return participation_gate_blocks(f.a->db(), now, 33 * CHAIN_1_PERCENT, flags, capture);
    }
};
} // namespace

BOOST_AUTO_TEST_CASE(participation_gate_passes_on_a_quorum_proof_after_a_stall) {
    {
        stalled st(0x1ADE5u);
        const auto next = st.u.timestamp + fc::seconds(st.f.a->db().block_interval());
        uint32_t flags = database::skip_nothing;
        BOOST_CHECK_MESSAGE(st.gate(next, flags), "(a) low participation and no proof must refuse");
        push_quorum_votes(*st.f.a, st.f.gp, st.f.keys, st.u, quorum_of(st.f.a->db()));
        BOOST_CHECK_MESSAGE(!st.gate(next, flags), "(b) a QC of head proves a quorum");
    }
    {
        stalled st(0x1ADE6u);
        const auto next = st.u.timestamp + fc::seconds(st.f.a->db().block_interval());
        uint32_t flags = database::skip_undo_history_check;
        BOOST_CHECK_MESSAGE(!st.gate(next, flags), "(c) enable-stale-production overrides the gate");
        BOOST_CHECK_EQUAL(flags, uint32_t(database::skip_undo_history_check));
        uint32_t none = database::skip_nothing;
        BOOST_CHECK_MESSAGE(!st.gate(st.u.timestamp + fc::seconds(CHAIN_EMERGENCY_UNSTICK_TIMEOUT_SEC), none),
                            "(d) the unstick rule proves the network needs this block");
    }
}

BOOST_AUTO_TEST_SUITE_END()
#endif
