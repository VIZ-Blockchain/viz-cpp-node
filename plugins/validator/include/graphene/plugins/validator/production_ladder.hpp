#pragma once

// The HF16 block-production ladder and the participation gate of the validator plugin, as
// free functions over the database: consensus_sim drives them without the plugin, p2p or a
// wall clock (#259). Time is an argument; nothing here reads a clock.

#include <graphene/chain/database.hpp>
#include <graphene/chain/hardfork.hpp>
#include <graphene/protocol/config.hpp>

#include <fc/log/logger.hpp>
#include <fc/optional.hpp>
#include <fc/variant_object.hpp>

#include <limits>
#include <string>

namespace graphene { namespace plugins { namespace validator_plugin {

enum class ladder_step { parent_qc, tc_skip, late_qc, unstick, wait_for_qc, retry };

struct hf16_block_plan {
    bool produce = false;          // false: caller returns not_time_yet
    ladder_step step = ladder_step::wait_for_qc;
    fc::optional<graphene::protocol::block_timeout_certificate>    skip_tc;
    fc::optional<graphene::protocol::block_timeout_certificate_v2> skip_tc_v2;
    fc::optional<graphene::protocol::block_qc_certificate>         late_qc;
};

// May switch head to a certified/canonical sibling and pop a QC-less head; reads no clock.
// `slot` is used in log text only.
inline hf16_block_plan plan_hf16_block(
        graphene::chain::database &db,
        const std::string &scheduled_validator,
        fc::time_point_sec scheduled_time,
        fc::time_point now_fine,
        uint32_t slot,
        uint32_t &skip_diag_head, std::string &skip_diag_why) {
        // The moved code was written under validator.cpp's using-directives (CHAIN_HARDFORK_18_VERSION
        // expands to an unqualified version(...)); keep them local so the header does not leak them.
        using namespace graphene::chain;
        using namespace graphene::protocol;
        const auto retry = [] { hf16_block_plan p; p.step = ladder_step::retry; return p; };
        bool unstuck = false;
        bool tc_popped = false;
        // HF16: a handoff block needs the parent's QC. Without it we skip
        // the slot rather than fork: votes keep arriving, and the next
        // producer (or we, next slot) builds once the quorum is there.
        // If a TC for a round after head's QC is here instead, head was given up
        // on: drop it and build on its (certified) parent with the TC (Jolteon).
        // The chain accepts a TC on ANY round strictly between our parent's QC round
        // and ours (validate_block_qc), so we look for the newest such TC rather
        // than only for TC(own_round-1): a stalled chain forms TCs on whichever
        // rounds time out, and requiring exactly own_round-1 never matches once
        // timeouts have piled up (mainnet stall 31.10.2026: TC(245..372) formed,
        // own_round-1 was 600, and the chain stood still).
        fc::optional<graphene::protocol::block_timeout_certificate> skip_tc;
        // HF18 form of the same certificate: its votes name the block they certified.
        fc::optional<graphene::protocol::block_timeout_certificate_v2> skip_tc_v2;
        bool waiting_for_qc = false;
        bool rebuild_on_anchor = false;
        // Late-QC head: the block to rebuild on is the one its QC certifies.
        fc::optional<graphene::protocol::block_id_type> rebuild_on;
        const uint32_t own_round = db.round_of(scheduled_time);
        // A certified sibling of a QC-less head is taken before any TC is looked for:
        // a TC rebuild would add one more uncertified sibling nobody votes for.
        try {
            // Read-lock pre-check: the write lock is taken only when a QC at head's
            // height names another block, not on every production tick.
            const bool sibling_qc = db.with_weak_read_lock([&]() {
                if (!db.block_needs_parent_qc(scheduled_validator)) return false;
                const auto qc = db.get_block_qc(db.head_block_num());
                return qc && qc->block_id != db.head_block_id();
            });
            if (sibling_qc) db.with_strong_write_lock([&]() { db.switch_head_to_certified_sibling(); });
            // No QC at head's height (the 18.11.2026 shape): converge on the sibling the
            // network's own votes name, so every producer stops minting a new one. Cheap
            // read-lock pre-check; the ranking reads votes and block ids only, so every
            // node computes the same answer.
            const bool canonical_differs = db.with_weak_read_lock([&]() {
                return db.canonical_sibling_id().valid();
            });
            if (canonical_differs) db.with_strong_write_lock([&]() { db.converge_to_canonical_sibling(); });
        } catch (const fc::exception &e) {
            wlog("Switch to certified sibling failed: ${e}", ("e", e.to_string()));
            return retry();
        }
        db.with_weak_read_lock([&]() {
            if (!db.block_needs_parent_qc(scheduled_validator)) return;
            const bool hf18 = db.has_hardfork(CHAIN_HARDFORK_18);
            const auto parent_cert = db.parent_qc_for_next_block(scheduled_validator);
            if (parent_cert.valid()) {
                // Head certified. A gap after it needs a TC between its round and
                // ours, or our block gets no votes. The certificate is checked
                // against exactly this parent QC, block id included from HF18.
                if (parent_cert->round + 1 >= own_round) return;
                if (hf18)
                    skip_tc_v2 = db.get_timeout_cert_between_v2(parent_cert->round, own_round,
                                                                parent_cert->round, parent_cert->block_id);
                else
                    skip_tc = db.get_timeout_cert_between(parent_cert->round, own_round, parent_cert->round);
                return;
            }
            waiting_for_qc = true;
            // Diagnostics (stand, netem 300 ms: TCs formed for 63 rounds, head never
            // dropped): say once per head why the TC skip is not taken.
            // Keyed by head AND reason: keyed by head alone, the first refusal
            // ("no TC yet") hid the real one for the rest of the stall.
            const auto skip_refused = [&](const std::string &why) {
                if (skip_diag_head == db.head_block_num() && skip_diag_why == why) return;
                skip_diag_head = db.head_block_num();
                skip_diag_why = why;
                wlog("TC skip of QC-less head #${h} refused for slot round ${r}: ${why}",
                     ("h", db.head_block_num())("r", own_round)("why", why));
            };
            const auto head = db.fetch_block_by_number(db.head_block_num());
            if (!head) return;
            const graphene::protocol::block_qc_certificate *parent_qc = nullptr;
            for (const auto &e : head->extensions)
                if (e.which() == 3) parent_qc = &e.get<graphene::protocol::block_qc_certificate>();
            // Head's parent is the HF16 activation block (the round anchor): head is
            // exempt from a parent QC and so is its replacement. If head's round timed
            // out (validators sent timeout votes before head arrived, so they will
            // never vote for it), drop head and rebuild on the anchor with no TC.
            // Without this the chain stalls for good right after activation
            // (21-validator stand, 22.10: TC 15/15 every slot, head #67 forever).
            if (!parent_qc) {
                const auto &dgp = db.get_dynamic_global_properties();
                const auto parent = db.fetch_block_by_id(head->previous);
                if (parent && dgp.round_anchor_time != fc::time_point_sec() &&
                    parent->timestamp <= dgp.round_anchor_time) {
                    // Any TC proves some round after the anchor timed out; the TC
                    // itself is not carried (the rebuild block has no parent QC), so
                    // the block id does not matter here — the max round makes every
                    // vote "below the cut".
                    if (hf18)
                        skip_tc_v2 = db.get_timeout_cert_between_v2(0, own_round,
                                std::numeric_limits<uint32_t>::max(), graphene::protocol::block_id_type());
                    else
                        skip_tc = db.get_timeout_cert_between(0, own_round, std::numeric_limits<uint32_t>::max());
                    rebuild_on_anchor = true;
                }
                return;
            }
            // The parent must be certified, and nobody who timed out may
            // have seen a QC above it (else our block would be invalid); the
            // window search already keeps only such certificates.
            if (hf18) {
                skip_tc_v2 = db.get_timeout_cert_between_v2(parent_qc->round, own_round,
                                                            parent_qc->round, parent_qc->block_id);
                if (!skip_tc_v2) {
                    const std::string why = "no usable TC between head's QC round and our round";
                    if (skip_diag_head != db.head_block_num() || skip_diag_why != why) {
                        skip_diag_head = db.head_block_num();
                        skip_diag_why = why;
                        // Name the cause, not just the verdict: on 01.11.2026 mainnet sat
                        // here with 12 usable votes of 13 and the log could not say whether
                        // votes were missing, claimed a higher QC round, or named another
                        // block at the parent's round (three voters on a divergent tip).
                        // Once per head: the walk verifies signatures in the rounds that
                        // could answer, so it is not something to repeat on every slot.
                        const auto d = db.diagnose_timeout_cert_window_v2(
                                parent_qc->round, own_round, parent_qc->round, parent_qc->block_id);
                        wlog("TC skip of QC-less head #${h} refused for slot round ${r}: "
                             "no usable TC between head's QC round ${a} and our round ${b} — "
                             "walked ${n} rounds, signatures checked in ${v}${budget}, "
                             "best ${k}/${q} at round ${c} (dropped: "
                             "${x} claimed a QC round above the parent's, ${y} named another "
                             "block at it, ${z} bad signature)",
                             ("h", db.head_block_num())("r", own_round)
                             ("a", parent_qc->round)("b", own_round)
                             ("n", d.rounds_scanned)("v", d.rounds_verified)
                             ("budget", d.sig_budget_spent ? " (budget spent: older rounds counted only)" : "")
                             ("k", d.usable)("q", d.quorum)("c", d.best_round)
                             ("x", d.above_parent_qc)("y", d.other_block)
                             ("z", d.bad_signature));
                    }
                    return;
                }
            } else {
                skip_tc = db.get_timeout_cert_between(parent_qc->round, own_round, parent_qc->round);
                if (!skip_tc) { skip_refused("no usable TC between head's QC round and our round"); return; }
            }
            // Late-QC head (it carries its grandparent's QC because its parent's
            // never formed): nothing between the certified block and head can get
            // a QC any more, so after the TC the proposal extends the certified
            // block itself, as Jolteon prescribes (extend high QC). Without this a
            // late-QC head that also misses its own QC stalls the chain for good
            // (21-validator stand, netem 300 ms: head #184 carried QC of #182).
            if (parent_qc->block_id != head->previous) {
                const auto certified = db.fetch_block_by_id(parent_qc->block_id);
                if (!certified || certified->block_num() < db.get_dynamic_global_properties().last_irreversible_block_num ||
                    db.head_block_num() - certified->block_num() > 2) {
                    skip_refused("head's QC certifies a block that cannot be rebuilt on");
                    return;
                }
                rebuild_on = parent_qc->block_id;
            }
            // Head activated HF18: the block we would rebuild on is pre-fork, so the
            // v2 TC cannot ride on it, and no v1 TC exists (everyone signed v2). Popping
            // anyway leaves us on the pre-fork parent, where the next tick builds a
            // TC-less block that gets no votes and activates HF18 again -- every slot,
            // with a fresh head time, so the 60 s unstick never fires. Keep head and
            // wait: the unstick builds on it.
            // ponytail: timestamp test is exact only when the version quorum held before
            // the HF time (mainnet 17/17); a late quorum falls back to the post-pop guard.
            if (skip_tc_v2) {
                const auto &hfp = db.get_hardfork_property_object();
                const auto base = db.fetch_block_by_id(rebuild_on ? *rebuild_on : head->previous);
                if (base && hfp.next_hardfork == CHAIN_HARDFORK_18_VERSION &&
                    base->timestamp < hfp.next_hardfork_time) {
                    skip_tc_v2.reset();
                    skip_refused("head activated HF18; its TC cannot ride on the pre-fork parent, waiting for the unstick");
                }
            }
        });
        if (waiting_for_qc && (skip_tc || skip_tc_v2)) {
            const auto skipped = db.head_block_id();
            const uint32_t skip_tc_round = skip_tc ? skip_tc->round : skip_tc_v2->round;
            ilog("TC for round ${r}: dropping QC-less head #${h} ${id}, building slot ${s} as ${w} on its parent",
                 ("r", skip_tc_round)("h", db.head_block_num())("id", skipped)("s", slot)("w", scheduled_validator));
            try {
                db.with_strong_write_lock([&]() {
                    db.pop_block();
                    // No-progress pop (committed/empty undo): head is still the block we meant to
                    // drop, so building now would put our TC block on top of it. Retry next tick.
                    FC_ASSERT(db.head_block_id() != skipped, "TC rebuild: pop_block() made no progress");
                    // Late-QC head: also drop its uncertified parent (at most one more).
                    if (rebuild_on && db.head_block_id() != *rebuild_on) db.pop_block();
                    FC_ASSERT(!rebuild_on || db.head_block_id() == *rebuild_on,
                              "TC rebuild: head is not the certified block");
                });
            } catch (const fc::exception &e) {
                wlog("Could not drop head ${id} for the TC: ${e}", ("id", skipped)("e", e.to_string()));
                return retry();
            }
            // The skipped block may itself have activated HF18 (only reachable when the
            // check above could not see it). A certificate selected on its state cannot
            // be carried on the pre-fork parent.
            if (skip_tc_v2 && db.with_weak_read_lock([&]() { return !db.has_hardfork(CHAIN_HARDFORK_18); }))
                return retry();
            // Our block now sits on the anchor: it needs no parent QC and may
            // carry no TC ("A TC goes only next to a parent QC").
            if (rebuild_on_anchor) { skip_tc.reset(); skip_tc_v2.reset(); }
            waiting_for_qc = false;
            tc_popped = true;
        }
        // Late-QC fallback. `now` is whole seconds with a +250 ms look-ahead, so the
        // lag check above lets us produce until ~750 ms after the slot, on 250 ms
        // ticks; the last one lands ~500 ms in. There, rather than lose the slot,
        // carry the grandparent QC head already carries; finality slips one slot.
        fc::optional<graphene::protocol::block_qc_certificate> late_qc;
        if (waiting_for_qc && !skip_tc && !skip_tc_v2 &&
            now_fine - fc::time_point(scheduled_time) >= fc::milliseconds(400)) {
            late_qc = db.with_weak_read_lock([&]() {
                return db.grandparent_qc_for_next_block(scheduled_validator, own_round);
            });
            if (late_qc)
                ilog("Late QC: head #${h} still uncertified at the end of slot ${s}; ${w} carries QC of #${g} instead",
                     ("h", db.head_block_num())("s", slot)("w", scheduled_validator)("g", late_qc->block_num));
        }
        // HF16 unstick (emergency, owner 01.11.2026): no QC and no usable TC after a
        // minute of silence -- produce the block without a parent certificate rather
        // than wait for one the network evidently cannot deliver. The rule reads chain
        // time only (database::emergency_unstick_block), so the validators of this block
        // reach the same verdict.
        if (waiting_for_qc && !skip_tc && !skip_tc_v2 && !late_qc &&
            db.with_weak_read_lock([&]() { return db.emergency_unstick_block(scheduled_time); })) {
            wlog("Unstick: head #${h} uncertified for ${g}s, producing slot ${s} as ${w} without a parent QC",
                 ("h", db.head_block_num())("s", slot)("w", scheduled_validator)
                 ("g", (scheduled_time - db.head_block_time()).to_seconds()));
            waiting_for_qc = false;
            unstuck = true;
        }
        if (waiting_for_qc && !skip_tc && !skip_tc_v2 && !late_qc) {
            ilog("Waiting for QC of head #${h} before producing slot ${s} as ${w}",
                 ("h", db.head_block_num())("s", slot)("w", scheduled_validator));
            return hf16_block_plan{};
        }

        hf16_block_plan plan;
        plan.produce = true;
        plan.skip_tc = skip_tc;
        plan.skip_tc_v2 = skip_tc_v2;
        plan.late_qc = late_qc;
        plan.step = late_qc ? ladder_step::late_qc
                  : tc_popped ? ladder_step::tc_skip
                  : unstuck ? ladder_step::unstick
                  : ladder_step::parent_qc;
        return plan;
}

// The non-emergency HF12 branch: true where the plugin refuses with low_participation (it also
// fills capture("pct")). Clears skip_undo_history_check on a healthy network.
inline bool participation_gate_blocks(
        graphene::chain::database &db,
        fc::time_point_sec now,
        uint32_t _required_validator_participation,
        uint32_t &_production_skip_flags,
        fc::mutable_variant_object &capture) {
        using namespace graphene::chain;
        uint32_t prate = db.validator_participation_rate();
        if (prate >= 33 * CHAIN_1_PERCENT) {
            // HEALTHY NETWORK: enforce safe defaults automatically.
            // Even if operator has enable-stale-production=true in config,
            // it's overridden because the network doesn't need it.
            // Clear the stale-production skip flag so that minority fork
            // detection is re-enabled now that the network is healthy.
            _production_skip_flags &= ~graphene::chain::database::skip_undo_history_check;
            // Participation is already >= 33%, no need to check again
        } else {
            // DISTRESSED NETWORK (participation < 33%, not yet emergency):
            // Honor manual config overrides -- operator may be trying to
            // accelerate recovery before the 1-hour timeout.
            //
            // HF16: the 128-slot window is the pre-BFT proxy for "is a
            // supermajority alive on my branch". A QC we hold for head or its
            // parent IS that proof, and the unstick rule (60 s of chain silence)
            // was written to produce exactly when the window says no. After any
            // stall the window stays below 33% for ~2 min, so without this the
            // chain the unstick block just restarted stops on the next slot:
            // mainnet 02.11.2026 21:47 -- one unstick block, then 31 min of
            // silence until an operator forced stale production, then emergency.
            // A minority partition cannot form a QC, so it stays bounded to one
            // uncertified block per unstick window.
            bool quorum_proven = false;
            if (db.has_hardfork(CHAIN_HARDFORK_16)) {
                db.with_weak_read_lock([&]() {
                    const uint32_t hn = db.head_block_num();
                    auto qc_on_branch = [&](uint32_t n) {
                        const auto qc = db.get_block_qc(n);
                        return qc && qc->block_id == db.find_block_id_for_num(n);
                    };
                    quorum_proven = qc_on_branch(hn) || (hn > 1 && qc_on_branch(hn - 1)) ||
                                    db.emergency_unstick_block(now);
                });
            }
            if (prate < _required_validator_participation && !quorum_proven) {
                if (_production_skip_flags & graphene::chain::database::skip_undo_history_check) {
                    // enable-stale-production=true: operator override, produce anyway
                    // to bootstrap/recover a fully stalled network where all nodes
                    // see low participation and would otherwise deadlock.
                    dlog("Validator participation is ${p}% but stale-production is enabled, "
                         "producing anyway to recover stalled network",
                         ("p", uint32_t(prate / CHAIN_1_PERCENT)));
                } else {
                    // Network partition guard: if participation is below 33%
                    // this node is likely in a minority network segment.
                    // Producing here risks two partitions simultaneously
                    // building chains — each seeing only the other segment's
                    // validators as absent, neither triggering minority_fork
                    // detection below (which requires ALL recent fork_db
                    // blocks to be ours).  Stopping production is the safe
                    // choice; use enable-stale-production=true to override
                    // when you know the low participation is caused by
                    // offline validators rather than a partition.
                    capture("pct", uint32_t(prate / CHAIN_1_PERCENT));
                    return true;
                }
            }
        }
        return false;
}

}}} // graphene::plugins::validator_plugin
