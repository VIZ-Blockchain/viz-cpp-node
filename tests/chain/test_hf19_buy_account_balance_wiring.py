#!/usr/bin/env python3
"""HF19 (VIZ 4.5.0): buy_account auction bid must be payable — wiring check. Source-level, no node.

Found 2027-01-02 (mail, confirmed in code): the auction branch of buy_account
(account_on_sale_start_time > head_block_time()) took any bid >= min_step without checking the
bidder's balance (`nab.balance -= op.account_offer_price`), so account_on_auction_expiration paid
the seller in full and left the bidder negative — one owner of two accounts gets spendable VIZ.
The direct-sale branch has had `FC_ASSERT(buyer.balance >= ...)` since HF11; the auction branch
(62b150c6, 2023) never did.

What this test guards, all source-level:
  1. hardfork.d/19.hf exists: number 19, time 1799712000 (2027-01-12 00:00:00 UTC, owner decision
     2027-01-02), version hardfork_version(version(4, 5, 0));
  2. 0-preamble.hf compiles 19 forks (CHAIN_NUM_HARDFORKS 19);
  3. both configs advertise 4.5.0 (the auto-vote of _generate_block reads CHAIN_HARDFORK_VERSION);
  4. database_hardfork.cpp registers HF19 time+version and has its apply_hardfork case;
  5. buy_account_evaluator closes the auction branch before HF19:
     FC_ASSERT(_db.has_hardfork(CHAIN_HARDFORK_19), ...);
  6. after HF19 the accepted bid requires available = buyer.balance + (same bidder ? current_bid)
     >= op.account_offer_price, the old own bid counted as returned.

Run: python3 tests/chain/test_hf19_buy_account_balance_wiring.py [--selftest]
"""
import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HF19 = ROOT / 'libraries' / 'chain' / 'hardfork.d' / '19.hf'
PREAMBLE = ROOT / 'libraries' / 'chain' / 'hardfork.d' / '0-preamble.hf'
CONFIG = ROOT / 'libraries' / 'protocol' / 'include' / 'graphene' / 'protocol' / 'config.hpp'
CONFIG_TESTNET = ROOT / 'libraries' / 'protocol' / 'include' / 'graphene' / 'protocol' / 'config_testnet.hpp'
HF_CPP = ROOT / 'libraries' / 'chain' / 'database_hardfork.cpp'
EVAL_CPP = ROOT / 'libraries' / 'chain' / 'chain_evaluator.cpp'

HF19_TIME = '1799712000'
HF19_VERSION = 'hardfork_version( version(4, 5, 0) )'


def _buy_account_body(text):
    """Text of buy_account_evaluator::do_apply (comment-masked) or None."""
    m = re.search(r'void\s+buy_account_evaluator::do_apply\s*\([^)]*\)\s*\{', text)
    if not m:
        return None
    depth, i = 0, m.end() - 1
    for i in range(m.end() - 1, len(text)):
        if text[i] == '{':
            depth += 1
        elif text[i] == '}':
            depth -= 1
            if depth == 0:
                return text[m.end():i]
    return None


def wiring_problems(src):
    """src: dict(relpath -> source text). Returns list of problems (empty = OK)."""
    p = []
    hf = src.get('hardfork.d/19.hf', '')
    if not re.search(r'#define\s+CHAIN_HARDFORK_19\s+19\b', hf):
        p.append('hardfork.d/19.hf: CHAIN_HARDFORK_19 19 is missing')
    if not re.search(r'#define\s+CHAIN_HARDFORK_19_TIME\s+' + HF19_TIME + r'\b', hf):
        p.append('hardfork.d/19.hf: CHAIN_HARDFORK_19_TIME is not the decided 2027-01-12 00:00:00 UTC epoch')
    if '2027-01-12 00:00:00 UTC' not in hf:
        p.append('hardfork.d/19.hf: the activation date comment is missing')
    if not re.search(r'#define\s+CHAIN_HARDFORK_19_VERSION\s+' + re.escape(HF19_VERSION), hf):
        p.append('hardfork.d/19.hf: CHAIN_HARDFORK_19_VERSION is not hardfork_version(version(4, 5, 0))')

    pre = src.get('hardfork.d/0-preamble.hf', '')
    if not re.search(r'#define\s+CHAIN_NUM_HARDFORKS\s+19\b', pre):
        p.append('0-preamble.hf: CHAIN_NUM_HARDFORKS is not 19 — HF19 is not compiled into the fork table')

    for key in ('config.hpp', 'config_testnet.hpp'):
        if not re.search(r'#define\s+CHAIN_VERSION\s+\(version\(4,\s*5,\s*0\)\)', src.get(key, '')):
            p.append('%s: CHAIN_VERSION is not version(4, 5, 0) — HF19 would never be voted by the node' % key)

    hf_cpp = src.get('database_hardfork.cpp', '')
    if not re.search(r'_hardfork_times\[CHAIN_HARDFORK_19\]\s*=\s*fc::time_point_sec\(CHAIN_HARDFORK_19_TIME\)\s*;', hf_cpp):
        p.append('database_hardfork.cpp: init_hardforks does not register CHAIN_HARDFORK_19_TIME')
    if not re.search(r'_hardfork_versions\[CHAIN_HARDFORK_19\]\s*=\s*CHAIN_HARDFORK_19_VERSION\s*;', hf_cpp):
        p.append('database_hardfork.cpp: init_hardforks does not register CHAIN_HARDFORK_19_VERSION')
    if not re.search(r'case\s+CHAIN_HARDFORK_19\s*:', hf_cpp):
        p.append('database_hardfork.cpp: apply_hardfork has no case CHAIN_HARDFORK_19')

    ev = src.get('chain_evaluator.cpp', '')
    body = _buy_account_body(ev)
    if body is None:
        p.append('chain_evaluator.cpp: buy_account_evaluator::do_apply is missing')
        return p
    if not re.search(r'FC_ASSERT\s*\(\s*_db\.has_hardfork\s*\(\s*CHAIN_HARDFORK_19\s*\)\s*,', body):
        p.append('chain_evaluator.cpp: the auction branch is not closed before HF19 '
                 '(FC_ASSERT(_db.has_hardfork(CHAIN_HARDFORK_19), ...) is missing)')
    if not re.search(r'asset\s+available\s*=\s*buyer\.balance\s*;', body):
        p.append('chain_evaluator.cpp: the HF19 balance check does not start from buyer.balance')
    if not re.search(r'if\s*\(\s*account\.current_bidder\s*==\s*op\.buyer\s*\)\s*\{?\s*available\s*\+=\s*account\.current_bid\s*;', body):
        p.append('chain_evaluator.cpp: the balance check does not count the own previous bid as returned')
    if not re.search(r'FC_ASSERT\s*\(\s*available\s*>=\s*op\.account_offer_price\s*,', body):
        p.append('chain_evaluator.cpp: the balance check is not FC_ASSERT(available >= op.account_offer_price)')
    return p


def load_sources():
    return {
        'hardfork.d/19.hf': HF19.read_text(),
        'hardfork.d/0-preamble.hf': PREAMBLE.read_text(),
        'config.hpp': CONFIG.read_text(),
        'config_testnet.hpp': CONFIG_TESTNET.read_text(),
        'database_hardfork.cpp': HF_CPP.read_text(),
        'chain_evaluator.cpp': EVAL_CPP.read_text(),
    }


MUTATIONS = {
    'hf19-time-changed': ('hardfork.d/19.hf', '#define CHAIN_HARDFORK_19_TIME 1799712000', '#define CHAIN_HARDFORK_19_TIME 1799712001'),
    'hf19-version-changed': ('hardfork.d/19.hf', HF19_VERSION, 'hardfork_version( version(4, 4, 0) )'),
    'num-hardforks-old': ('hardfork.d/0-preamble.hf', '#define CHAIN_NUM_HARDFORKS 19', '#define CHAIN_NUM_HARDFORKS 18'),
    'config-version-old': ('config.hpp', '#define CHAIN_VERSION                         (version(4, 5, 0))',
                           '#define CHAIN_VERSION                         (version(4, 4, 5))'),
    'testnet-version-old': ('config_testnet.hpp', '#define CHAIN_VERSION                         (version(4, 5, 0))',
                            '#define CHAIN_VERSION                         (version(4, 4, 5))'),
    'time-not-registered': ('database_hardfork.cpp',
                            '_hardfork_times[CHAIN_HARDFORK_19] = fc::time_point_sec(CHAIN_HARDFORK_19_TIME);',
                            '// removed'),
    'prefork-gate-removed': ('chain_evaluator.cpp',
                             'FC_ASSERT(_db.has_hardfork(CHAIN_HARDFORK_19),\n                                "Account auction bids are disabled until hardfork 19 (buy_account balance check).");',
                             '// removed'),
    'refund-not-counted': ('chain_evaluator.cpp', 'available += account.current_bid;', '/* no refund */'),
    'balance-assert-weakened': ('chain_evaluator.cpp',
                                'FC_ASSERT(available >= op.account_offer_price,', 'FC_ASSERT(true || available >= op.account_offer_price,'),
}


def selftest():
    base = load_sources()
    failures = []
    for name, (key, old, new) in MUTATIONS.items():
        if base[key].count(old) != 1:
            failures.append('%s: anchor found %d times in %s -- mutation did not land' % (name, base[key].count(old), key))
            continue
        mutated = dict(base)
        mutated[key] = base[key].replace(old, new, 1)
        if not wiring_problems(mutated):
            failures.append('%s: stayed GREEN (the check it targets is vacuous)' % name)
        else:
            print('RED as expected: %s' % name)
    for f in failures:
        print('BAD: %s' % f, file=sys.stderr)
    if failures:
        return 1
    print('PASS: %d mutations, every one red' % len(MUTATIONS))
    return 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--selftest', action='store_true')
    if parser.parse_args().selftest:
        return selftest()
    problems = wiring_problems(load_sources())
    for x in problems:
        print('FINDING: %s' % x)
    if problems:
        return 1
    print('PASS: HF19 buy_account balance gate is wired')
    return 0


if __name__ == '__main__':
    sys.exit(main())
