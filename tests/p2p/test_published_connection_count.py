#!/usr/bin/env python3
"""The connection count other threads read is published by the p2p thread, not walked.

p2p_plugin::get_connections_count() is called from the validator loop and from
validator_guard. It used to walk the peer map that the p2p thread mutates. It now reads
an atomic that only the p2p thread writes, at every point where a peer's counted state
can change: after each message, on both disconnect paths and after the periodic tick.
This checks that wiring in the sources, then compiles the production count, publish and
disconnect code and compares the published count with the synchronous one.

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
# --- Behaviour: the published count against the synchronous one ---------------------------
# get_connections_count_sync() runs get_connection_count() on the p2p thread. The fixture
# below is that thread: it compiles the production get_connection_count(), handle_disconnect()
# and the publish/read pair, plus the statements of the read loop and of the periodic loop
# that publish, and compares the two counts as the first peer becomes active and as the
# last one disconnects.
import tempfile


def inline(name, ret):
    """An inline member defined in the class body of the header."""
    at = header.index(name + '(')
    return ret + ' ' + method(header[at:], name + '(')


message_step = re.search(r'bool msg_ok = on_message\(peer, msg\);\s*\n\s*publish_connection_count\(\);', read_loop)
periodic_step = re.search(r'periodic_task\(\);\s*\n\s*publish_connection_count\(\);', node)

fixture = r'''
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>
#define wlog(...) ((void)0)
#define DLT_LOG_DGRAY ""
#define DLT_LOG_RESET ""
namespace fc {
struct microseconds { int64_t v = 0; int64_t count() const { return v; } };
inline microseconds seconds(int64_t s) { return {s * 1000000}; }
struct time_point { int64_t v = 0; static time_point now() { return {1}; }
    bool operator!=(const time_point& o) const { return v != o.v; }
    microseconds operator-(const time_point& o) const { return {v - o.v}; }
    time_point operator+(microseconds m) const { return {v + m.v}; }
    uint32_t sec_since_epoch() const { return uint32_t(v / 1000000); } };
}
enum dlt_peer_lifecycle_state { DLT_PEER_LIFECYCLE_CONNECTING, DLT_PEER_LIFECYCLE_HANDSHAKING,
    DLT_PEER_LIFECYCLE_SYNCING, DLT_PEER_LIFECYCLE_ACTIVE, DLT_PEER_LIFECYCLE_DISCONNECTED, DLT_PEER_LIFECYCLE_BANNED };
using peer_id = uint64_t;
struct dlt_peer_state {
    static constexpr uint32_t INITIAL_RECONNECT_BACKOFF_SEC = 30;
    static constexpr uint32_t MAX_RECONNECT_BACKOFF_SEC = 3600;
    std::string endpoint; dlt_peer_lifecycle_state lifecycle_state = DLT_PEER_LIFECYCLE_HANDSHAKING;
    fc::time_point connected_since, disconnected_since, next_reconnect_attempt;
    fc::microseconds last_connection_duration; uint32_t reconnect_backoff_sec = 30, expected_next_block = 0;
    bool is_incoming = false; std::deque<std::vector<char>> send_queue; };
struct socket_stub { void close() {} };
struct fiber_stub { bool valid() const { return false; } void cancel_and_wait(const char*) {} };
struct message { dlt_peer_lifecycle_state becomes; };
struct dlt_p2p_node {
    std::map<peer_id, dlt_peer_state> _peer_states;
    std::map<peer_id, std::shared_ptr<socket_stub>> _connections;
    std::map<peer_id, fiber_stub> _read_fibers;
    std::set<peer_id> _disconnect_in_progress, _peer_sending;
    std::atomic<uint32_t> _published_connection_count{0};
    void refresh_peer_lib_cache() {}
    void periodic_task() {}
    // What a hello reply, a sync transition or a ban does inside on_message().
    bool on_message(peer_id peer, const message& msg) { _peer_states[peer].lifecycle_state = msg.becomes; return true; }
    uint32_t get_connection_count() const;
    void handle_disconnect(peer_id peer, const std::string& reason, bool skip_backoff_increase = false);
    @PUBLISH@
    @READ@
    bool read_loop_step(peer_id peer, const message& msg) { @MESSAGE_STEP@ return msg_ok; }
    void periodic_loop_step() { @PERIODIC_STEP@ }
};
@COUNT@
@DISCONNECT@
int main() {
    int bad = 0;
    dlt_p2p_node n;
    auto same = [&](uint32_t expected, const char* when) {
        const uint32_t published = n.get_published_connection_count(), sync = n.get_connection_count();
        if (published != sync || sync != expected) {
            std::cerr << "FAIL: " << when << ": published " << published << ", synchronous " << sync
                      << ", expected " << expected << "\n"; ++bad; } };

    same(0, "no peers");
    n._peer_states[1].endpoint = "out";                            // outbound, HANDSHAKING
    n._peer_states[2].endpoint = "in"; n._peer_states[2].is_incoming = true;
    n.periodic_loop_step();
    same(0, "peers still handshaking");

    n.read_loop_step(1, {DLT_PEER_LIFECYCLE_ACTIVE});
    same(1, "the first peer becomes active");
    n.read_loop_step(2, {DLT_PEER_LIFECYCLE_SYNCING});
    same(2, "a second peer starts syncing");
    n.read_loop_step(2, {DLT_PEER_LIFECYCLE_BANNED});
    same(1, "a peer is banned by its own message");
    n.read_loop_step(2, {DLT_PEER_LIFECYCLE_ACTIVE});
    same(2, "back to two");

    n.handle_disconnect(2, "connection closed");                   // incoming: the entry is erased
    same(1, "an incoming peer disconnects");
    n.handle_disconnect(1, "connection closed");                   // outbound: kept as DISCONNECTED
    same(0, "the last peer disconnects");

    // A transition made off the read loops is picked up by the next periodic tick.
    n._peer_states[1].lifecycle_state = DLT_PEER_LIFECYCLE_ACTIVE;
    if (n.get_published_connection_count() != 0) { std::cerr << "FAIL: premise: nothing published it yet\n"; ++bad; }
    n.periodic_loop_step();
    same(1, "after the periodic tick");

    if (bad) return 1;
    std::cout << "PASS: the published count equals the synchronous one from the first active peer to the last disconnect\n";
}
'''
fixture = (fixture.replace('@PUBLISH@', inline('publish_connection_count', 'void'))
           .replace('@READ@', inline('get_published_connection_count', 'uint32_t'))
           .replace('@MESSAGE_STEP@', message_step.group(0))
           .replace('@PERIODIC_STEP@', periodic_step.group(0))
           .replace('@COUNT@', method(node, 'uint32_t dlt_p2p_node::get_connection_count() const'))
           .replace('@DISCONNECT@', disconnect))

with tempfile.TemporaryDirectory(prefix='viz-published-count-') as tmp:
    p = Path(tmp)
    (p / 'test.cpp').write_text(fixture)
    r = subprocess.run(['c++', '-std=c++17', '-O0', '-Wall', '-Wextra', '-Wno-unused-parameter',
                        '-Wno-unused-variable', str(p / 'test.cpp'), '-o', str(p / 'test')])
    if r.returncode:
        sys.exit('FAIL: the production count/publish/disconnect code does not compile against the fixture')
    sys.exit(subprocess.run([str(p / 'test')]).returncode)
