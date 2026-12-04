# consensus_sim

Deterministic in-process multi-node consensus harness for VIZ.

## Build

```
cmake -DBUILD_CONSENSUS_TESTS=ON ..
make consensus_sim_tests -j4
```

The harness compiles at `-O1 -g -fsanitize=address,undefined`. Chain code
itself is unchanged.

## Run

```
./tests/consensus_sim/consensus_sim_tests
```

Run a specific suite:

```
./tests/consensus_sim/consensus_sim_tests --run_test=equivocation_suite
./tests/consensus_sim/consensus_sim_tests --run_test=equivocation_suite/seed_sweep_one_hundred_all_fire     # all 100 seeds
./tests/consensus_sim/consensus_sim_tests --run_test=equivocation_suite/seed_sweep_one_hundred_all_fire/_3  # seeds 30-39
```

Run every case as its own process, N at a time (what CI does; prints the
slowest cases at the end):

```
cd build/tests/consensus_sim
python3 ../../../tests/consensus_sim/run_parallel.py ./consensus_sim_tests -j4
python3 ../../../tests/consensus_sim/run_parallel.py ./consensus_sim_tests --filter equivocation_suite
```

The case list is read from two Boost.Test listings that must agree, and CI
passes `--min-cases` (118 for a regular build, 176 with `BUILD_TESTNET=ON`) so
a test file dropped from the build fails the job instead of shrinking it.
Raise the floors in `.github/workflows/tests.yml` when you add cases.

The chain code has pre-existing ASan/UBSan findings (a base-pointer delete in
`evaluator_registry`, version/asset alignment) unrelated to the harness. Run
with `ASAN_OPTIONS=new_delete_type_mismatch=0:detect_leaks=0
UBSAN_OPTIONS=halt_on_error=0:print_stacktrace=0` to get past them.

## HF16 production safety regressions

Build with `BUILD_TESTNET=ON` and `BUILD_CONSENSUS_TESTS=ON`, including
`scenarios/test_hf16_production_safety.cpp` in the testnet `SCENARIO_SOURCES`, then run:

```
./tests/consensus_sim/consensus_sim_tests --run_test=hf16_production_safety_suite
```

These native scenarios exercise `database::generate_block` with real signatures
and FC serialization: future/equal-round evidence is deferred until a strictly
later round; old-key evidence is discarded; header certificates/proofs are
budgeted before transactions, and postponed transactions remain pending. The
key-rotation and near-full-block scenarios use isolated fixture state changes;
none connects to a network or uses a live database.

HF16 production assembles its header against committed head state before
re-applying pending transactions. The budget includes QC/TC, proofs, version
extensions, the producer name, and transaction-count varuint growth, and is
bounded by both configured and absolute block limits. Consensus validation,
wire formats and pre-HF16 packing policy are unchanged.

For a fast offline check without the native dependency build:

```
python3 tests/consensus_sim/production_safety_offline.py
```

This compiles the actual evidence-selection and transaction-packing loops from
`database.cpp` with explicit mock state/size/signature functions, and checks
header/budget ordering. It covers rejection/retention boundaries, replaced
keys, the absolute size cap and count-prefix growth. It **does not** execute the
database, actual signature recovery, FC serialization or consensus validation,
and does not replace the native scenarios. `PRODUCTION_SOURCE=/path/database.cpp`
can select an unmodified baseline for a RED comparison. Temporary compiler
artifacts use `TMPDIR`, or the platform's default temporary directory.

## Validator production ladder

`production_ladder_suite` (`scenarios/test_production_ladder.cpp`) runs the
validator plugin's HF16 block-production ladder and participation gate. Both live
in `plugins/validator/include/graphene/plugins/validator/production_ladder.hpp`
as free functions over the database, so the suite calls the code `vizd` runs,
with time as an argument and without the plugin, p2p or a wall clock. It covers
the ordinary steps (parent QC, wait, late QC, unstick, pre-HF16) and replays the
01.11, 02.11 and 05.11.2026 mainnet stalls. It is built only with
`BUILD_TESTNET=ON` and `-DCHAIN_TESTNET_VALIDATORS=4` or `21`. To prove each
stall replay fails on the pre-fix logic, run
`python3 tests/consensus_sim/ladder_mutation_check.py --build-dir <build dir>`.
It mutates the header, rebuilds, expects the matching case to go red, and
restores the header afterwards.

## Coverage

```
cmake -DBUILD_CONSENSUS_TESTS=ON -DWITH_COVERAGE=ON ..
make consensus_sim_tests -j4
./tests/consensus_sim/consensus_sim_tests
make consensus_sim_coverage
open build/coverage/index.html
```

Coverage instruments `graphene_chain`, `graphene_protocol`, and the harness
itself. The report filters to those three trees.

## Reproducing failures

When an invariant violates, the scenario writes
`tests/consensus_sim/failures/<seed>-<scenario>.log` with the seed, scenario
name, config, full event log, final per-node state, and the triggering
report. Re-run the same seed by re-invoking the test — seeds are stored in
the scenario configs and deterministic.

## Determinism

Every scenario is seed-driven. Same seed -> byte-identical event log
(verified by `test_determinism_replay`). If a run flakes, that itself is a
bug — most likely a stray `now()` or a hash-randomized container in chain
code.

## Current state

- Milestone 2: deterministic harness, single-witness genesis, 7-node smoke,
  determinism replay, failure log.
- Milestone 3: `fault_injector` facade with real equivocation. A shadow
  `simulated_node` is caught up to canonical state at height N-1, a no-op
  `account_metadata_operation` tx is injected into the shadow's pool to
  force a different transaction_merkle_root, and the shadow produces
  block_b at the same `(witness, slot, when)` as prod's block_a. Bus is
  partitioned {prod} vs {everyone else} for that slot, so block_a stays
  with prod and block_b reaches the rest. `chains_consistent` fires at
  the equivocation slot.

## Known limitations

- Slot producer signs every block with the genesis witness; multi-witness
  key rotation is a follow-up. With `CHAIN_NUM_INITIATORS=0` genesis,
  `CHAIN_COMMITTEE_ACCOUNT` owns every slot, so the equivocation scenario
  is unaffected — but heterogeneous-witness scenarios cannot be expressed
  until rotation lands.
- No heal-and-reorg scenario yet: `instruct_equivocation` partitions the
  bus and never heals, so the divergence is detected but not resolved by
  the harness. Reorg behavior under heal is the next fault to script.
