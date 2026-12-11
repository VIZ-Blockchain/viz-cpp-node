#!/usr/bin/env python3
"""Node-level check: a JSON-RPC batch completes in order across a transaction confirmation.

The batch is [broadcast_transaction_synchronous(tx1), broadcast_transaction(tx2),
get_dynamic_global_properties]. Element 1 answers only when tx1 is in a block, i.e. from
the applied_block notification, which the chain emits under a read lock. The batch then
continues with element 2, whose push needs the write lock. Answered inside the
notification, that push waited for a lock its own thread kept out and failed on the lock
timeout. Answered on the request pool, all three elements succeed, in order.

Then two independent requests wait for their confirmations and the first one's connection
is closed before the block: the second must still get its answer, and the first one's
transaction must still be in the chain.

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
import socket
import subprocess
import sys
import tempfile
import time
import urllib.parse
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


def post(args, payload):
    req = urllib.request.Request(args.http, data=json.dumps(payload).encode(),
                                 headers={'Content-Type': 'application/json'})
    with urllib.request.urlopen(req, timeout=args.timeout) as r:
        return json.loads(r.read())


def closed_connection_case(args):
    """Returns the problems found."""
    gone, kept = sign_transfers(args, 2)
    sync = 'network_broadcast_api.broadcast_transaction_synchronous'
    url = urllib.parse.urlparse(args.http)
    body = json.dumps(call(sync, [gone], 1)).encode()
    # Start right after a block, so the request is accepted well before the next one confirms it.
    dgp = lambda: post(args, call('database_api.get_dynamic_global_properties', [], 0))['result']['head_block_number']
    head = dgp()
    while dgp() == head:
        time.sleep(0.02)
    s = socket.create_connection((url.hostname, url.port), timeout=10)
    s.sendall(b'POST / HTTP/1.1\r\nHost: node\r\nContent-Type: application/json\r\n'
              b'Content-Length: %d\r\n\r\n' % len(body) + body)
    time.sleep(0.4)   # the node has accepted the request; its confirmation is the next block
    s.close()
    reply = post(args, call(sync, [kept], 2))
    if not (reply.get('result') or {}).get('block_num'):
        return ['the independent request got no confirmation: %r' % (reply,)]
    # The abandoned request's transaction went in first, so it is in that block or the one before.
    # (Broadcasting it again proves nothing: an identical known transaction is accepted.)
    memo = gone['operations'][0][1]['memo']
    found = False
    for num in (reply['result']['block_num'], reply['result']['block_num'] - 1):
        block = post(args, call('database_api.get_block', [num], 3)).get('result') or {}
        found = found or memo in json.dumps(block)
    if not found:
        return ['the transaction of the closed connection is not in the chain']
    print('PASS: a connection closed before delivery; the independent request was confirmed in block #%d'
          % reply['result']['block_num'])
    return []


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
    reply = post(args, batch)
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
    if not problems:
        print('PASS: batch answered in order across the confirmation of tx1 in block #%d (%.1f s)'
              % (reply[0]['result']['block_num'], took))
    problems += closed_connection_case(args)
    for p in problems:
        print('FAIL: ' + p)
    sys.exit(1 if problems else 0)


if __name__ == '__main__':
    main()
