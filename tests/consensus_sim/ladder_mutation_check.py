#!/usr/bin/env python3
"""Each production_ladder_suite case must fail on the pre-fix logic it replays (#259).

The fixes predate the extraction into production_ladder.hpp, so each mutation re-creates the
pre-fix line in place, rebuilds consensus_sim_tests and runs the one case that replays that
stall. A case that stays green under its mutation is vacuous. The header is restored (and the
binary rebuilt) whatever happens.

Needs a BUILD_TESTNET build with CHAIN_TESTNET_VALIDATORS 4 or 21 and BUILD_CONSENSUS_TESTS=ON.

Run: python3 tests/consensus_sim/ladder_mutation_check.py --build-dir build-ladder
"""
import argparse
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LADDER_HPP = ROOT / 'plugins' / 'validator' / 'include' / 'graphene' / 'plugins' / 'validator' / 'production_ladder.hpp'

# name: (anchor, replacement, case that must turn red)
MUTATIONS = {
    # Mainnet 01.11.2026: only TC(own_round - 1) was looked for.
    'tc-window-exact': (
        'skip_tc = db.get_timeout_cert_between(parent_qc->round, own_round, parent_qc->round);',
        'skip_tc = db.get_timeout_cert_between(own_round - 2, own_round, parent_qc->round);',
        'tc_pileup_skips_the_head_with_an_old_tc'),
    'tc-window-exact-v2': (
        'skip_tc_v2 = db.get_timeout_cert_between_v2(parent_qc->round, own_round,',
        'skip_tc_v2 = db.get_timeout_cert_between_v2(own_round - 2, own_round,',
        'tc_pileup_skips_the_head_with_an_old_tc_v2'),
    # Mainnet 05.11.2026: the certified sibling was never taken.
    'sibling-switch-removed': (
        'if (sibling_qc) db.with_strong_write_lock([&]() { db.switch_head_to_certified_sibling(); });',
        '(void)sibling_qc;',
        'certified_sibling_is_taken_before_any_rebuild'),
    # Mainnet 02.11.2026: the gate refused on the 128-slot window alone.
    'gate-ignores-quorum': (
        'if (prate < _required_validator_participation && !quorum_proven) {',
        'if (prate < _required_validator_participation) {',
        'participation_gate_passes_on_a_quorum_proof_after_a_stall'),
    'unstick-removed': (
        'db.with_weak_read_lock([&]() { return db.emergency_unstick_block(scheduled_time); })',
        'false',
        'unstick_after_the_timeout_of_chain_silence'),
    # #326: a pop that reverted nothing went on to build the TC block on the head it meant to drop.
    'tc-pop-unguarded': (
        'FC_ASSERT(db.head_block_id() != skipped, "TC rebuild: pop_block() made no progress");',
        '',
        'tc_rebuild_gives_the_slot_up_while_head_cannot_be_popped'),
    'late-qc-removed': (
        '>= fc::milliseconds(400)',
        '>= fc::milliseconds(400000)',
        'late_qc_carries_the_grandparent_qc_at_the_end_of_the_slot'),
}


def build(build_dir):
    r = subprocess.run(['cmake', '--build', str(build_dir), '--target', 'consensus_sim_tests'],
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    if r.returncode != 0:
        raise RuntimeError(f'build failed:\n{r.stderr[-2000:]}')


BOOST_TESTS_FAILED = 201  # 200 is a setup error, e.g. no case matches the name


def case_result(build_dir, case):
    """'green', 'red', or a description of why the case did not run."""
    exe = build_dir / 'tests' / 'consensus_sim' / 'consensus_sim_tests'
    r = subprocess.run([str(exe), f'--run_test=production_ladder_suite/{case}'],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if r.returncode == 0:
        return 'green'
    if r.returncode == BOOST_TESTS_FAILED:
        return 'red'
    return f'did not run (exit {r.returncode}; renamed case?)'


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--build-dir', required=True, type=Path)
    build_dir = parser.parse_args().build_dir.resolve()
    original = LADDER_HPP.read_text()
    failures = []
    try:
        for name, (old, new, case) in MUTATIONS.items():
            n = original.count(old)
            if n != 1:
                failures.append(f'{name}: anchor found {n} times -- mutation did not land')
                continue
            LADDER_HPP.write_text(original.replace(old, new, 1))
            try:
                build(build_dir)
            except RuntimeError as e:
                failures.append(f'{name}: {e}')
                continue
            result = case_result(build_dir, case)
            if result == 'red':
                print(f'RED as expected: {name}', flush=True)
            elif result == 'green':
                failures.append(f'{name}: {case} stayed GREEN (the scenario is vacuous)')
            else:
                failures.append(f'{name}: {case} {result}')
    finally:
        LADDER_HPP.write_text(original)
        build(build_dir)
    for f in failures:
        print(f'BAD: {f}', file=sys.stderr)
    if failures:
        return 1
    print(f'PASS: {len(MUTATIONS)} mutations, every one red')
    return 0


if __name__ == '__main__':
    sys.exit(main())
