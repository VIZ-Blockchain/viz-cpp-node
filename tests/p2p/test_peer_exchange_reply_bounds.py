#!/usr/bin/env python3
"""Peer exchange: a reply is read only when we asked, and only up to our own per-reply cap.

Compiles the production on_dlt_peer_exchange_reply() against a stub node and counts how
many endpoints it adopts and dials. Offline handler test, no sockets.

Run: python3 tests/p2p/test_peer_exchange_reply_bounds.py [--baseline]
  --baseline  run against origin/master (expected to fail before the fix).
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from test_corruption_recovery import method

ROOT = Path(__file__).resolve().parents[2]
PATH = 'libraries/network/dlt_p2p_node.cpp'
source = (subprocess.check_output(['git', 'show', 'origin/master:' + PATH], cwd=ROOT, text=True)
          if '--baseline' in sys.argv else (ROOT / PATH).read_text())
handler = method(source, 'void dlt_p2p_node::on_dlt_peer_exchange_reply(')

# The flag the reply handler checks must be raised where we send our request.
periodic = method(source, 'void dlt_p2p_node::periodic_peer_exchange(')
if not re.search(r'peer_exchange_reply_pending\s*=\s*true', periodic):
    sys.exit('FAIL: periodic_peer_exchange() never marks a reply as expected')

fixture = r'''
#include <cstdint>
#include <iostream>
#include <map>
#include <set>
#include <vector>
using peer_id = int;
using node_id_t = int;
namespace fc {
struct time_point { long v = 0; static time_point now() { return {}; } };
namespace ip {
struct address { uint32_t a; };
struct endpoint { uint32_t a; uint16_t port;
    address get_address() const { return {a}; }
    bool operator<(const endpoint& o) const { return a != o.a ? a < o.a : port < o.port; } };
} }
struct dlt_known_peer { fc::ip::endpoint endpoint; mutable node_id_t node_id; mutable fc::time_point last_seen;
    bool operator<(const dlt_known_peer& o) const { return endpoint < o.endpoint; } };
struct peer_info { fc::ip::endpoint endpoint; node_id_t node_id; };
struct dlt_peer_exchange_reply { std::vector<peer_info> peers; };
struct peer_state { bool peer_exchange_reply_pending = false; };
struct dlt_p2p_node {
    bool _isolated_peers = false;
    node_id_t _node_id = 1;
    uint32_t _peer_exchange_max_per_reply = 10, _peer_exchange_max_per_subnet = 1000, _max_connections = 1000;
    std::map<peer_id, peer_state> _peer_states;
    std::map<peer_id, int> _connections;
    std::set<dlt_known_peer> _known_peers;
    int dials = 0;
    static bool is_routable_endpoint(const fc::ip::endpoint&) { return true; }
    uint32_t count_peers_in_subnet(const fc::ip::address&) const { return 0; }
    void connect_to_peer(const fc::ip::endpoint&) { ++dials; }
    void record_packet_result(peer_id, bool) {}
    void on_dlt_peer_exchange_reply(peer_id peer, const dlt_peer_exchange_reply& reply);
};
HANDLER
static dlt_peer_exchange_reply reply_of(uint32_t n, uint32_t base) {
    dlt_peer_exchange_reply r;
    for (uint32_t i = 0; i < n; ++i) r.peers.push_back({{base + i, 2001}, int(100 + base + i)});
    return r;
}
int main() {
    int bad = 0;
    auto check = [&](bool ok, const char* what) { if (!ok) { std::cerr << "FAIL: " << what << "\n"; ++bad; } };

    dlt_p2p_node n; n._peer_states[7];
    n.on_dlt_peer_exchange_reply(7, reply_of(5, 1000));
    check(n.dials == 0 && n._known_peers.empty(), "an unsolicited reply is ignored");
    n.on_dlt_peer_exchange_reply(99, reply_of(5, 1000));
    check(n.dials == 0, "a reply from an unknown peer is ignored");

    n._peer_states[7].peer_exchange_reply_pending = true;
    n.on_dlt_peer_exchange_reply(7, reply_of(10, 2000));
    check(n.dials == 10 && n._known_peers.size() == 10, "exactly the cap: every entry adopted");
    check(!n._peer_states[7].peer_exchange_reply_pending, "the answer clears the pending flag");
    n.on_dlt_peer_exchange_reply(7, reply_of(5, 3000));
    check(n.dials == 10, "a second reply to one request is ignored");

    n._peer_states[7].peer_exchange_reply_pending = true;
    n.on_dlt_peer_exchange_reply(7, reply_of(11, 4000));
    check(n.dials == 20, "cap + 1: the extra entry is dropped");

    n._peer_states[7].peer_exchange_reply_pending = true;
    n.on_dlt_peer_exchange_reply(7, reply_of(50000, 5000));
    check(n.dials == 30 && n._known_peers.size() == 30, "a huge reply costs no more than the cap");

    if (bad) return 1;
    std::cout << "PASS: peer exchange replies read only when asked, capped per reply\n";
}
'''.replace('HANDLER', handler)

with tempfile.TemporaryDirectory(prefix='viz-peer-exchange-') as tmp:
    p = Path(tmp)
    (p / 'test.cpp').write_text(fixture)
    subprocess.run(['c++', '-std=c++17', '-O0', '-Wall', '-Wextra', '-Wno-unused-parameter',
                    str(p / 'test.cpp'), '-o', str(p / 'test')], check=True)
    sys.exit(subprocess.run([str(p / 'test')]).returncode)
