#!/usr/bin/env python3
"""Stall detector: one line per problem and exit 1, silent exit 0 when the chain is healthy.

Every stall since 2026-10-31 was noticed by people (issue #261). Run this from cron and
mail/page on a non-zero exit:

    python3 scripts/stall_check.py --url http://node-a:8090 --url http://node-b:8090

Alerts when, on any endpoint:
  - it does not answer;
  - head block time lags the wall clock by more than --max-lag seconds
    (default CHAIN_EMERGENCY_UNSTICK_TIMEOUT_SEC = 60);
  - head - last irreversible block exceeds --max-lib-gap blocks;
  - emergency consensus is active;
and when two endpoints report different block ids at the same height (fork).

Codes: 0 healthy; 1 at least one problem; 4 --selftest failed (the check itself is broken).

Run: python3 scripts/stall_check.py [--url URL ...] [--selftest]
"""
import argparse
import calendar
import json
import sys
import time
import urllib.request


def fetch(url):
    req = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "call",
                      "params": ["database_api", "get_dynamic_global_properties", []]})
    with urllib.request.urlopen(urllib.request.Request(url, req.encode()), timeout=20) as r:
        return json.loads(r.read())["result"]


def problems(states, now, max_lag, max_lib_gap):
    """states: {url: dgpo dict, or an Exception if the endpoint failed}."""
    out = []
    ids_at = {}
    for url, s in states.items():
        if isinstance(s, Exception):
            out.append(f"{url}: unreachable: {s}")
            continue
        head = s["head_block_number"]
        lag = now - calendar.timegm(time.strptime(s["time"], "%Y-%m-%dT%H:%M:%S"))
        if lag > max_lag:
            out.append(f"{url}: head #{head} is {int(lag)} s old (limit {max_lag})")
        gap = head - s["last_irreversible_block_num"]
        if gap > max_lib_gap:
            out.append(f"{url}: LIB is {gap} blocks behind head #{head} (limit {max_lib_gap})")
        if s.get("emergency_consensus_active"):
            out.append(f"{url}: emergency consensus is active at head #{head}")
        ids_at.setdefault(head, {})[url] = s["head_block_id"]
    # shortcut: a fork is seen only when two endpoints are polled at the same height;
    # compare get_block_header at the lower head if forks need catching on every run.
    for head, ids in ids_at.items():
        if len(set(ids.values())) > 1:
            out.append(f"fork at #{head}: " + ", ".join(f"{u}={i}" for u, i in ids.items()))
    return out


def selftest():
    now = calendar.timegm((2026, 12, 4, 12, 0, 30, 0, 0, 0))
    ok = {"head_block_number": 1000, "head_block_id": "aa", "time": "2026-12-04T12:00:29",
          "last_irreversible_block_num": 998, "emergency_consensus_active": False}

    def n(**states):
        return problems(states, now, 60, 3000)

    cases = [
        ("healthy", n(a=ok, b=ok), 0),
        ("stalled head", n(a={**ok, "time": "2026-12-04T11:59:29"}), 1),
        ("lag at the limit is fine", n(a={**ok, "time": "2026-12-04T11:59:30"}), 0),
        ("frozen LIB", n(a={**ok, "head_block_number": 5000}), 1),
        ("emergency", n(a={**ok, "emergency_consensus_active": True}), 1),
        ("pre-HF node without the emergency field", n(a={k: v for k, v in ok.items() if k != "emergency_consensus_active"}), 0),
        ("fork at the same height", n(a=ok, b={**ok, "head_block_id": "bb"}), 1),
        ("different heights are not a fork", n(a=ok, b={**ok, "head_block_number": 1001, "head_block_id": "bb"}), 0),
        ("unreachable", n(a=ok, b=OSError("refused")), 1),
    ]
    bad = [f"{label}: {got}" for label, got, want in cases if len(got) != want]
    for line in bad:
        print("SELFTEST FAIL", line)
    return 4 if bad else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--url", action="append", help="RPC endpoint, repeatable (default https://api.viz.world)")
    ap.add_argument("--max-lag", type=int, default=60)
    ap.add_argument("--max-lib-gap", type=int, default=3000)
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()
    if args.selftest:
        return selftest()
    states = {}
    for url in args.url or ["https://api.viz.world"]:
        try:
            states[url] = fetch(url)
        except Exception as e:  # any failure to answer is itself the alert
            states[url] = e
    found = problems(states, time.time(), args.max_lag, args.max_lib_gap)
    for line in found:
        print(line)
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
