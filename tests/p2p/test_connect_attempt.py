#!/usr/bin/env python3
"""connect_to_peer: a dial that finishes late touches the peer entry only if it is still
the current attempt.

The TCP connect yields for as long as the dial takes. Meanwhile the entry can be erased,
or time out of CONNECTING (5 s) and be reused under the same peer id by a later dial; a
lookup by peer id alone then handed the old socket to the new attempt. This compiles the
production connect_to_peer() against a stub node whose connect_to() runs a hook while it
"yields". Offline handler test, no sockets.

Run: python3 tests/p2p/test_connect_attempt.py [--baseline]
  --baseline  run against origin/master (expected to fail before the fix).
"""
from pathlib import Path
import subprocess
import sys
import tempfile
from test_corruption_recovery import method

ROOT = Path(__file__).resolve().parents[2]
PATH = 'libraries/network/dlt_p2p_node.cpp'
source = (subprocess.check_output(['git', 'show', 'origin/master:' + PATH], cwd=ROOT, text=True)
          if '--baseline' in sys.argv else (ROOT / PATH).read_text())
handler = method(source, 'void dlt_p2p_node::connect_to_peer(')

fixture = r'''
#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>
#define dlog(...) ((void)0)
#define wlog(...) ((void)0)
#define DLT_LOG_DGRAY ""
#define DLT_LOG_GREEN ""
#define DLT_LOG_RESET ""
namespace fc {
struct microseconds { int64_t v = 0; };
inline microseconds seconds(int64_t s) { return {s * 1000000}; }
struct time_point { int64_t v = 0; static time_point now() { return {}; }
    time_point operator+(microseconds) const { return *this; } };
struct exception { std::string d; std::string to_detail_string() const { return d; } const char* what() const { return d.c_str(); } };
namespace ip { struct endpoint { int port = 0; bool operator==(const endpoint& o) const { return port == o.port; } }; }
std::function<void(const ip::endpoint&)> on_dial;   // runs while connect_to "yields"
struct tcp_socket { int closed = 0; ip::endpoint ep;
    void connect_to(const ip::endpoint& e) { ep = e; if (on_dial) { auto f = on_dial; on_dial = nullptr; f(e); } }
    void close() { ++closed; } };
}
enum dlt_peer_lifecycle_state { DLT_PEER_LIFECYCLE_CONNECTING, DLT_PEER_LIFECYCLE_HANDSHAKING,
    DLT_PEER_LIFECYCLE_ACTIVE, DLT_PEER_LIFECYCLE_DISCONNECTED, DLT_PEER_LIFECYCLE_BANNED };
using node_id_t = int;
using peer_id = uint64_t;
struct dlt_peer_state {
    fc::ip::endpoint endpoint; dlt_peer_lifecycle_state lifecycle_state = DLT_PEER_LIFECYCLE_DISCONNECTED;
    fc::time_point state_entered_time, connected_since, disconnected_since, next_reconnect_attempt;
    uint64_t connect_attempt = 0; uint32_t reconnect_backoff_sec = 0; fc::microseconds last_connection_duration;
    node_id_t node_id = 0; };
struct hello {}; inline hello message(hello h) { return h; }
struct thread_stub { std::vector<std::function<void()>> q;
    void async(std::function<void()> f, const char*) { q.push_back(std::move(f)); }
    void run() { while (!q.empty()) { auto f = q.front(); q.erase(q.begin()); f(); } } };
struct dlt_p2p_node {
    uint32_t _max_connections = 10;
    peer_id _next_peer_id = 1;
    uint64_t _connect_attempt_seq = 0;
    std::map<peer_id, dlt_peer_state> _peer_states;
    std::map<peer_id, std::shared_ptr<fc::tcp_socket>> _connections;
    std::unique_ptr<thread_stub> _thread{new thread_stub};
    std::vector<peer_id> hellos, read_loops;
    hello build_hello_message() { return {}; }
    void send_message(peer_id p, hello) { hellos.push_back(p); }
    void start_read_loop(peer_id p) { read_loops.push_back(p); }
    void connect_to_peer(const fc::ip::endpoint& ep);
};
HANDLER
int main() {
    int bad = 0;
    auto check = [&](bool ok, const char* what) { if (!ok) { std::cerr << "FAIL: " << what << "\n"; ++bad; } };
    const fc::ip::endpoint ep{2001};

    {   // 1. A slow dial outlives CONNECTING; the reconnect reuses the pid and its dial is current.
        dlt_p2p_node n;
        n.connect_to_peer(ep);                       // attempt A, pid 1, queued
        std::shared_ptr<fc::tcp_socket> b_sock;
        fc::on_dial = [&](const fc::ip::endpoint&) { // while A is dialing:
            n._peer_states[1].lifecycle_state = DLT_PEER_LIFECYCLE_DISCONNECTED;   // 5 s timeout
            n.connect_to_peer(ep);                   // attempt B reuses pid 1 (queued behind A)
        };
        n._thread->run();                            // A finishes late, then B runs
        check(n._peer_states.size() == 1, "the reconnect reuses the entry");
        check(n.hellos.size() == 1 && n.read_loops.size() == 1, "one hello and one read loop, from B only");
        check(n._peer_states[1].lifecycle_state == DLT_PEER_LIFECYCLE_HANDSHAKING, "B owns the entry");
    }
    {   // 2. A superseded dial that fails must not mark the current attempt DISCONNECTED.
        dlt_p2p_node n;
        n.connect_to_peer(ep);
        fc::on_dial = [&](const fc::ip::endpoint&) {
            n._peer_states[1].lifecycle_state = DLT_PEER_LIFECYCLE_DISCONNECTED;
            n.connect_to_peer(ep);                   // B: CONNECTING, its dial still queued
            throw fc::exception{"Connection timed out"};
        };
        auto a = std::move(n._thread->q.front()); n._thread->q.erase(n._thread->q.begin());
        a();
        check(n._peer_states[1].lifecycle_state == DLT_PEER_LIFECYCLE_CONNECTING,
              "A's failure leaves B CONNECTING");
    }
    {   // 3. The entry is erased while dialing: nothing is registered.
        dlt_p2p_node n;
        n.connect_to_peer(ep);
        fc::on_dial = [&](const fc::ip::endpoint&) { n._peer_states.erase(1); };
        n._thread->run();
        check(n._connections.empty() && n.hellos.empty() && n._peer_states.empty(),
              "an erased entry gets no socket and is not recreated");
    }
    {   // 4. The ordinary case still connects.
        dlt_p2p_node n;
        n.connect_to_peer(ep);
        n._thread->run();
        check(n._connections.size() == 1 && n.hellos.size() == 1 &&
              n._peer_states[1].lifecycle_state == DLT_PEER_LIFECYCLE_HANDSHAKING, "a plain dial connects");
    }
    if (bad) return 1;
    std::cout << "PASS: a late dial touches its peer entry only while it is the current attempt\n";
}
'''.replace('HANDLER', handler)

with tempfile.TemporaryDirectory(prefix='viz-connect-attempt-') as tmp:
    p = Path(tmp)
    (p / 'test.cpp').write_text(fixture)
    subprocess.run(['c++', '-std=c++17', '-O0', '-Wall', '-Wextra', '-Wno-unused-parameter',
                    str(p / 'test.cpp'), '-o', str(p / 'test')], check=True)
    sys.exit(subprocess.run([str(p / 'test')]).returncode)
