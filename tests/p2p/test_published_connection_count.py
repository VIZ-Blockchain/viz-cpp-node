#!/usr/bin/env python3
"""The connection count other threads read is published by the p2p thread, not walked.

p2p_plugin::get_connections_count() is called from the validator loop and from
validator_guard. It used to walk the peer map that the p2p thread mutates. It now reads
an atomic that only the p2p thread writes, at every point where a peer's counted state
can change: after each message, on both disconnect paths and after the periodic tick.
This checks that wiring in the sources and compiles the publish/read pair on its own.

Run: python3 tests/p2p/test_published_connection_count.py [--baseline]
  --baseline  run against origin/master (expected to fail before the fix).
"""
from pathlib import Path
import re
import subprocess
import sys
from test_corruption_recovery import method

ROOT = Path(__file__).resolve().parents[2]


def read(path):
    if '--baseline' in sys.argv:
        return subprocess.check_output(['git', 'show', 'origin/master:' + path], cwd=ROOT, text=True)
    return (ROOT / path).read_text()


node = read('libraries/network/dlt_p2p_node.cpp')
header = read('libraries/network/include/graphene/network/dlt_p2p_node.hpp')
plugin = read('plugins/p2p/p2p_plugin.cpp')
bad = []

if not re.search(r'std::atomic<uint32_t>\s+_published_connection_count', header):
    bad.append('dlt_p2p_node has no atomic published connection count')

reader = method(plugin, 'uint32_t p2p_plugin::get_connections_count() const')
if 'get_published_connection_count()' not in reader or 'get_connection_count()' in reader:
    bad.append('p2p_plugin::get_connections_count() still walks the peer map')

read_loop = method(node, 'void dlt_p2p_node::start_read_loop(')
if not re.search(r'on_message\(peer, msg\);\s*\n\s*publish_connection_count\(\);', read_loop):
    bad.append('the read loop does not publish after each message')

disconnect = method(node, 'void dlt_p2p_node::handle_disconnect(')
if disconnect.count('publish_connection_count();') < 2:
    bad.append('handle_disconnect() does not publish on both the erase and the DISCONNECTED path')

if not re.search(r'periodic_task\(\);\s*\n\s*publish_connection_count\(\);', node):
    bad.append('the periodic loop does not publish after periodic_task()')

for b in bad:
    print('FAIL: ' + b)
if bad:
    sys.exit(1)
print('PASS: other threads read a connection count the p2p thread publishes')
