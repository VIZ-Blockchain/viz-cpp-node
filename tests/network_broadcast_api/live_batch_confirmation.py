#!/usr/bin/env python3
"""Node-level check: a JSON-RPC batch completes in order across a transaction confirmation.

The batch is [broadcast_transaction_synchronous(tx1), broadcast_transaction(tx2),
get_dynamic_global_properties]. Element 1 answers only when tx1 is in a block, i.e. from
the applied_block notification, which the chain emits under a read lock. The batch then
continues with element 2, whose push needs the write lock. Answered inside the
notification, that push waited for a lock its own thread kept out and failed on the lock
timeout. Answered on the request pool, all three elements succeed, in order.

Needs a running node that produces blocks (a one-validator testnet is enough) and a
cli_wallet binary to sign two transfers. Not run in CI: CI starts no node.

Run:
  python3 tests/network_broadcast_api/live_batch_confirmation.py \\
      --http http://127.0.0.1:8090 --ws ws://127.0.0.1:8091 \\
      --cli-wallet build/programs/cli_wallet/cli_wallet --wif <active WIF of FROM> \\
      --from viz --to committee
"""
import argparse
import json
import re
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path


def sign_transfers(args, count):
    """Signed, not broadcast, transfers from cli_wallet (it fills TaPoS and expiration)."""
    with tempfile.TemporaryDirectory(prefix='viz-live-batch-') as tmp:
        cmds = ['set_password pw', 'unlock pw', 'import_key ' + args.wif]
        cmds += ['transfer %s %s "0.001 VIZ" "live-batch-%d-%d" false' % (args.frm, args.to, i, time.time_ns())
                 for i in range(count)]
        out = subprocess.run([str(Path(args.cli_wallet).resolve()), '-s', args.ws, '-w', str(Path(tmp) / 'w.json'),
                              '-C', ' && '.join(cmds)], capture_output=True, text=True, timeout=120,
                             cwd=tmp).stdout
    txs = []
    for line in out.splitlines():
        line = line.strip()
        if line.startswith('"{') and 'operations' in line:
            tx = json.loads(json.loads(line))
            for k in ('transaction_id', 'block_num', 'transaction_num'):
                tx.pop(k, None)
            txs.append(tx)
    if len(txs) != count:
        sys.exit('FAIL: cli_wallet signed %d of %d transfers:\n%s' % (len(txs), count, out[-2000:]))
    return txs


def call(method, params, rid):
    api, name = method.split('.')
    return {'jsonrpc': '2.0', 'id': rid, 'method': 'call', 'params': [api, name, params]}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--http', required=True)
    ap.add_argument('--ws', required=True)
    ap.add_argument('--cli-wallet', required=True)
    ap.add_argument('--wif', required=True)
    ap.add_argument('--from', dest='frm', required=True)
    ap.add_argument('--to', required=True)
    ap.add_argument('--timeout', type=int, default=180, help='seconds; covers a slow block')
    args = ap.parse_args()

    tx1, tx2 = sign_transfers(args, 2)
    batch = [call('network_broadcast_api.broadcast_transaction_synchronous', [tx1], 1),
             call('network_broadcast_api.broadcast_transaction', [tx2], 2),
             call('database_api.get_dynamic_global_properties', [], 3)]
    started = time.time()
    req = urllib.request.Request(args.http, data=json.dumps(batch).encode(),
                                 headers={'Content-Type': 'application/json'})
    with urllib.request.urlopen(req, timeout=args.timeout) as r:
        reply = json.loads(r.read())
    took = time.time() - started

    problems = []
    if not isinstance(reply, list) or [e.get('id') for e in reply] != [1, 2, 3]:
        problems.append('batch reply is not three answers in order: %r' % (reply,))
    else:
        for e in reply:
            if 'error' in e:
                problems.append('element %s failed: %s' % (e['id'], json.dumps(e['error'])[:400]))
        confirmed = reply[0].get('result') or {}
        if not confirmed.get('block_num'):
            problems.append('element 1 has no confirmation: %r' % (reply[0],))
        dgp = reply[2].get('result') or {}
        if confirmed.get('block_num') and dgp.get('head_block_number', 0) < confirmed['block_num']:
            problems.append('element 3 ran before element 1 was confirmed')
    for p in problems:
        print('FAIL: ' + p)
    if problems:
        sys.exit(1)
    print('PASS: batch answered in order across the confirmation of tx1 in block #%d (%.1f s)'
          % (reply[0]['result']['block_num'], took))


if __name__ == '__main__':
    main()
