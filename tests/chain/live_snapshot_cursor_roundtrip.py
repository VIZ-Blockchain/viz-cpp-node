#!/usr/bin/env python3
"""Live round trip: a snapshot import leaves every index cursor where a replay leaves it.

Runs three testnet nodes from one vizd binary (BUILD_TESTNET=ON):

  A  produces blocks and runs operations that leave an index with its newest object
     deleted (withdraw_vesting_route: two routes, the newer one removed) and an index
     empty with a nonzero cursor (vesting_delegation: delegated, then taken back).
     A then exports a snapshot.
  B  imports A's snapshot and exports its own at the same head.
  C  replays A's block log, with no snapshot involved, and exports at the same head.

The cursors (index_next_id) of B must equal C's. That is what makes the next id an
imported node hands out (a pm_* market, bet, ...) the same as a replayed node's. The
transaction index is the exception: its objects are node-local dedupe records that a
replay does not recreate, so it is compared with A, the node that exported it. Then
the importer's handling of the format variants, on copies of A's snapshot:

  old      index_next_id removed (an exporter from before the cursors travelled): imports
           with a warning; the cursors fall back to max(id)+1 and are reported, not failed.
  partial  the entry of an index that holds objects removed: the import is refused.
  empty    the entry of an index without objects removed: refused as well. An empty index
           still has a cursor (here 1), and the map of this format names every chain index.
  meta     A's snapshot as it is, imported by a node that runs prediction_market_api: A does
           not, so its map has no pm_market_meta entry, and the import must still go through.

Prediction markets: A waits for the PM hardfork (the testnet activates one hardfork after
another, about 200 blocks), registers an oracle and creates two markets, so the snapshot
carries pm_* objects. After the comparison B (imported) and C (replayed) each produce
blocks and create one more market; the id it gets must be the same on both. No market is
deleted here: a finalized market is collected only after pm_closed_market_retention_sec
(5 days by default), so "newest object deleted" is exercised on withdraw_vesting_route.

Not run in CI: CI starts no node. Takes about ten minutes (blocks, then the imports).

Run:
  python3 tests/chain/live_snapshot_cursor_roundtrip.py \\
      --vizd build-tn/programs/vizd/vizd --cli-wallet build-tn/programs/cli_wallet/cli_wallet \\
      --workdir /tmp/viz-cursor-roundtrip
"""
import argparse
import hashlib
import json
import shutil
import signal
import subprocess
import sys
import time
import urllib.request
import zlib
from pathlib import Path

COMMITTEE_WIF = '5Hw9YPABaFxa2LooiANLrhUK5TPryy8f7v9Y1rk923PuYqbYdfC'   # share/vizd/config/config_testnet.ini
VIZ_WIF = '5JabcrvaLnBTCkCVFX5r4rmeGGfuJuVp4NAKRNLTey6pxhRQmf4'         # config_testnet.hpp initiator key
HTTP, WS = 28090, 28091

BASE = '''p2p-endpoint = 127.0.0.1:24243
webserver-thread-pool-size = 4
webserver-http-endpoint = 127.0.0.1:{http}
webserver-ws-endpoint = 127.0.0.1:{ws}
shared-file-size = 1G
plugin = chain p2p json_rpc webserver network_broadcast_api database_api snapshot {extra}
enable-stale-production = true
required-participation = 0
{producer}
[log.console_appender.stderr]
stream=std_error
[logger.default]
level=info
appenders=stderr
'''


def write_config(d, produce, plugins=''):
    producer = 'validator = "committee"\nprivate-key = %s' % COMMITTEE_WIF if produce else ''
    (d / 'config.ini').write_text(BASE.format(http=HTTP, ws=WS, extra=('validator ' if produce else '') + plugins,
                                              producer=producer))


def rpc(method, params):
    api, name = method.split('.')
    body = json.dumps({'jsonrpc': '2.0', 'id': 1, 'method': 'call', 'params': [api, name, params]}).encode()
    with urllib.request.urlopen(urllib.request.Request('http://127.0.0.1:%d' % HTTP, data=body), timeout=10) as r:
        return json.loads(r.read())['result']


def wallet(cli_wallet, d, cmds, timeout=900):
    """cli_wallet in d with these commands; returns its output and how many reached a block."""
    first = not (d / 'wallet.json').exists()
    cmds = (['set_password pw', 'unlock pw', 'import_key ' + VIZ_WIF] if first else ['unlock pw']) + cmds
    out = subprocess.run([str(Path(cli_wallet).resolve()), '-s', 'ws://127.0.0.1:%d' % WS,
                          '-w', str(d / 'wallet.json'), '-C', ' && '.join(cmds)],
                         capture_output=True, text=True, timeout=timeout, cwd=d)
    with open(d / 'wallet.log', 'a') as log:
        log.write(out.stdout + out.stderr)
    return out.stdout.count('"block_num\\": ')


def create_market(title):
    stamp = lambda hours: time.strftime('%Y-%m-%dT%H:%M:%S', time.gmtime(time.time() + hours * 3600))
    return ('pm_create_market viz viz 0 ["yes","no"] "%s" 0 "0.000 VIZ" 0 0 "100.000 VIZ" 0 "%s" "%s" 0 "" true'
            % (title, stamp(1), stamp(2)))


def run_once(vizd, d, *extra, expect_ok=True):
    """vizd with a startup action that exits (create-snapshot); returns its log."""
    log = d / ('run-%d.log' % time.time_ns())
    with open(log, 'w') as out:
        rc = subprocess.run([vizd, '-d', str(d), *extra], stdout=out, stderr=subprocess.STDOUT, timeout=600).returncode
    text = log.read_text(errors='replace')
    if expect_ok and rc != 0:
        sys.exit('FAIL: vizd %s exited %d, see %s' % (' '.join(extra), rc, log))
    return rc, text


def read_snapshot(path):
    return json.loads(zlib.decompress(Path(path).read_bytes()))


def fc_json(v):
    return json.dumps(v, separators=(',', ':'), ensure_ascii=False)


def write_snapshot(snap, path):
    # The header carries sha256 of the state as fc::json writes it; recompute it the same way.
    snap['header']['payload_checksum'] = hashlib.sha256(fc_json(snap['state']).encode()).hexdigest()
    Path(path).write_bytes(zlib.compress(fc_json(snap).encode()))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--vizd', required=True)
    ap.add_argument('--cli-wallet', required=True)
    ap.add_argument('--workdir', required=True)
    args = ap.parse_args()
    vizd = str(Path(args.vizd).resolve())
    work = Path(args.workdir)
    if work.exists():
        shutil.rmtree(work)
    a, b, c = work / 'A', work / 'B', work / 'C'
    for d in (a, b, c):
        d.mkdir(parents=True)

    # --- A: produce and run the operations ---------------------------------------------------
    write_config(a, produce=True)
    node = subprocess.Popen([vizd, '-d', str(a)], stdout=open(a / 'producer.log', 'w'), stderr=subprocess.STDOUT)
    try:
        for _ in range(60):
            try:
                if rpc('database_api.get_dynamic_global_properties', [])['head_block_number'] >= 2:
                    break
            except Exception:
                pass
            time.sleep(1)
        included = wallet(args.cli_wallet, a, [
            'transfer_to_vesting viz viz "1000.000 VIZ" true',
            'set_withdraw_vesting_route viz committee 30 false true',
            'set_withdraw_vesting_route viz anonymous 30 false true',
            'set_withdraw_vesting_route viz anonymous 0 false true',          # newest route removed
            'delegate_vesting_shares viz committee "10.000000 SHARES" true',
            'delegate_vesting_shares viz committee "0.000000 SHARES" true'])    # delegation index empties
        if included != 6:
            sys.exit('FAIL: %d of 6 operations reached a block, see %s' % (included, a / 'wallet.log'))
        for _ in range(600):   # HF14 (4.0.0) enables the pm_* operations
            if int(rpc('database_api.get_hardfork_version', []).split('.')[0]) >= 4:
                break
            time.sleep(1)
        else:
            sys.exit('FAIL: A did not reach the prediction-market hardfork')
        included = wallet(args.cli_wallet, a, ['pm_oracle_register viz "5000.000 VIZ" 0 "0.000 VIZ" "" "" "" false true',
                                               create_market('m0'), create_market('m1')])
        if included != 3:
            sys.exit('FAIL: %d of 3 prediction-market operations reached a block, see %s' % (included, a / 'wallet.log'))
    finally:
        node.send_signal(signal.SIGINT)
        node.wait(timeout=120)

    write_config(a, produce=False)
    run_once(vizd, a, '--create-snapshot', str(work / 'A.vizjson'))
    snap_a = read_snapshot(work / 'A.vizjson')
    head = snap_a['header']['snapshot_block_num']
    if hashlib.sha256(fc_json(snap_a['state']).encode()).hexdigest() != snap_a['header']['payload_checksum']:
        sys.exit('FAIL: cannot reproduce the snapshot checksum from Python; the variants below would be refused for that')
    cur_a = dict(snap_a['state'].get('index_next_id') or {})
    if not cur_a:
        sys.exit('FAIL: A exported no index_next_id')
    # transaction objects are node-local dedupe records: a replay does not recreate them, so
    # the producer's own cursor already differs from a replay's, and no operation names one
    # by id. Compared with the producer (A) instead of the replay.
    NODE_LOCAL = ('transaction',)
    print('A: head #%s, withdraw_vesting_route %d stored / cursor %d, vesting_delegation %d / %d'
          % (head, len(snap_a['state'].get('withdraw_vesting_route', [])), cur_a['withdraw_vesting_route'],
             len(snap_a['state'].get('vesting_delegation', [])), cur_a['vesting_delegation']))

    # --- C: replay-only --------------------------------------------------------------------
    (c / 'state').mkdir()
    for f in ('block_log', 'block_log.index', 'dlt_block_log', 'dlt_block_log.index'):
        if (a / 'state' / f).exists():
            shutil.copy2(a / 'state' / f, c / 'state' / f)
    write_config(c, produce=False)
    run_once(vizd, c, '--replay-blockchain', '--create-snapshot', str(work / 'C.vizjson'))
    cur_c = read_snapshot(work / 'C.vizjson')['state']['index_next_id']
    for k in NODE_LOCAL:
        cur_c[k] = cur_a[k]

    # --- B: import, then export at the same head --------------------------------------------
    def import_and_export(name, snapshot_path, expect_ok=True, plugins=''):
        """Import (its own run: the importer renames the file it consumed and does not reach
        --create-snapshot), stop at A's head, then export from the imported state."""
        d = work / name
        if d.exists():
            shutil.rmtree(d)
        d.mkdir()
        write_config(d, produce=False, plugins=plugins)
        shutil.copy2(snapshot_path, d / 'in.vizjson')
        log_path = d / 'import.log'
        node = subprocess.Popen([vizd, '-d', str(d), '--snapshot', str(d / 'in.vizjson')],
                                stdout=open(log_path, 'w'), stderr=subprocess.STDOUT)
        imported = False
        for _ in range(240):
            if node.poll() is not None:
                break
            try:
                imported = rpc('database_api.get_dynamic_global_properties', [])['head_block_number'] == head
            except Exception:
                pass
            if imported:
                break
            time.sleep(0.5)
        if node.poll() is None:
            node.send_signal(signal.SIGINT)
            node.wait(timeout=120)
        log = log_path.read_text(errors='replace')
        if not imported:
            if expect_ok:
                sys.exit('FAIL: %s did not import, see %s' % (name, log_path))
            return None, log
        run_once(vizd, d, '--create-snapshot', str(work / (name + '.vizjson')))
        return read_snapshot(work / (name + '.vizjson'))['state']['index_next_id'], log

    problems = []
    if cur_a != cur_c:
        problems.append('A (producer) and C (replay) disagree: %r' % {k: (cur_a.get(k), cur_c.get(k)) for k in cur_c if cur_a.get(k) != cur_c.get(k)})
    cur_b, _ = import_and_export('B', work / 'A.vizjson')
    diff = {k: (cur_b.get(k), cur_c[k]) for k in cur_c if cur_b.get(k) != cur_c[k]}
    if diff:
        problems.append('imported node B differs from replay C (import, replay): %r' % diff)
    else:
        print('PASS: imported cursors equal the replay node\'s for all %d indices' % len(cur_c))
    for k in ('withdraw_vesting_route', 'vesting_delegation'):
        if cur_c[k] <= len(snap_a['state'].get(k, [])):
            problems.append('case not exercised: %s cursor %d with %d stored' % (k, cur_c[k], len(snap_a['state'].get(k, []))))

    # --- prediction markets: the next id on the imported node and on the replayed one -------
    def next_market(name, d):
        """Produce on this node, create one more market, export; the market ids it then holds."""
        write_config(d, produce=True)
        node = subprocess.Popen([vizd, '-d', str(d)], stdout=open(d / 'producer.log', 'w'), stderr=subprocess.STDOUT)
        try:
            for _ in range(180):
                try:
                    if rpc('database_api.get_dynamic_global_properties', [])['head_block_number'] >= head + 2:
                        break
                except Exception:
                    pass
                time.sleep(1)
            else:
                return 'did not produce past #%s, see %s' % (head, d / 'producer.log')
            if wallet(args.cli_wallet, d, [create_market('next')]) != 1:
                return 'could not create a market, see %s' % (d / 'wallet.log')
        finally:
            node.send_signal(signal.SIGINT)
            node.wait(timeout=120)
        write_config(d, produce=False)
        run_once(vizd, d, '--create-snapshot', str(work / (name + '-next.vizjson')))
        return sorted(m['id'] for m in read_snapshot(work / (name + '-next.vizjson'))['state']['pm_market'])

    markets_a = sorted(m['id'] for m in snap_a['state'].get('pm_market', []))
    next_b, next_c = next_market('B', work / 'B'), next_market('C', c)
    if isinstance(next_b, str) or isinstance(next_c, str):
        problems.append('next market id: imported node: %r; replayed node: %r' % (next_b, next_c))
    elif next_b != next_c or len(next_b) != len(markets_a) + 1 or next_b[-1] != cur_c['pm_market']:
        problems.append('the next market got a different id: A held %r (cursor %d), imported node now %r, replayed node %r'
                        % (markets_a, cur_c['pm_market'], next_b, next_c))
    else:
        print('PASS: with markets %r in the snapshot, the next market got id %d on the imported node and on the replayed one'
              % (markets_a, next_b[-1]))

    # --- format variants ---------------------------------------------------------------------
    old = read_snapshot(work / 'A.vizjson')
    del old['state']['index_next_id']
    write_snapshot(old, work / 'A-old.vizjson')
    cur_old, log = import_and_export('B-old', work / 'A-old.vizjson')
    if cur_old is None or 'carries no index cursors' not in log:
        problems.append('old-format snapshot did not import with the warning')
    else:
        print('PASS: old format imports with a warning; cursors that fall back to max(id)+1: %r'
              % {k: (cur_old[k], cur_c[k]) for k in cur_c if cur_old.get(k) != cur_c[k]})

    partial = read_snapshot(work / 'A.vizjson')
    del partial['state']['index_next_id']['withdraw_vesting_route']
    write_snapshot(partial, work / 'A-partial.vizjson')
    cur_p, log = import_and_export('B-partial', work / 'A-partial.vizjson', expect_ok=False)
    if cur_p is not None or 'no entry for' not in log:
        problems.append('a map without the entry of a non-empty index was not refused')
    else:
        print('PASS: a map without the entry of a non-empty index is refused')

    empty = read_snapshot(work / 'A.vizjson')
    del empty['state']['index_next_id']['vesting_delegation']
    write_snapshot(empty, work / 'A-empty.vizjson')
    cur_e, log = import_and_export('B-empty', work / 'A-empty.vizjson', expect_ok=False)
    if cur_e is not None or 'no entry for' not in log:
        problems.append('a map without the entry of an empty index was not refused')
    else:
        print('PASS: a map without the entry of an empty index is refused')

    # A runs without prediction_market_api, so its map has no pm_market_meta entry. A node that
    # does run the plugin has that index, empty after the import, and must still take the map.
    if 'pm_market_meta' in cur_a:
        problems.append('premise: A exported a pm_market_meta cursor without the plugin')
    cur_m, log = import_and_export('B-meta', work / 'A.vizjson', expect_ok=False, plugins='prediction_market_api')
    if cur_m is None:
        problems.append('a node with prediction_market_api refused a map from a node without it, see %s'
                        % (work / 'B-meta' / 'import.log'))
    else:
        print('PASS: a node with prediction_market_api imports a map without the pm_market_meta entry; '
              'its cursor there: %r' % cur_m.get('pm_market_meta'))

    for p in problems:
        print('FAIL: ' + p)
    sys.exit(1 if problems else 0)


if __name__ == '__main__':
    main()
