#!/usr/bin/env python3
"""Spam strikes: a run of malformed packets blocks the sender's IP; fork-time strikes do not.

Compiles the production record_packet_result(), soft_ban_peer(), block_incoming_ip(),
is_ip_blocked() and emergency_peer_reset() against a stub node. Offline, no sockets.

Run: python3 tests/p2p/test_spam_ip_block.py
"""
from pathlib import Path
import subprocess
import sys
import tempfile
from test_corruption_recovery import method

ROOT = Path(__file__).resolve().parents[2]
source = (ROOT / 'libraries/network/dlt_p2p_node.cpp').read_text()
methods = '\n'.join(method(source, sig + '(') for sig in (
    'void dlt_p2p_node::block_incoming_ip', 'bool dlt_p2p_node::is_ip_blocked',
    'void dlt_p2p_node::emergency_peer_reset', 'bool dlt_p2p_node::record_packet_result',
    'void dlt_p2p_node::soft_ban_peer'))

fixture = r"""
#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#define ilog(...) ((void)0)
#define wlog(...) ((void)0)
using peer_id = int;
namespace fc {
struct seconds { long s; explicit seconds(long v) : s(v) {} };
struct time_point { long v = 0; static long clock; static time_point now() { return {clock}; }
    time_point operator+(seconds d) const { return {v + d.s}; }
    bool operator>=(const time_point& o) const { return v >= o.v; } };
long time_point::clock = 1000;
namespace ip {
struct address { uint32_t a; explicit operator uint32_t() const { return a; } };
struct endpoint { uint32_t a = 0; uint16_t port = 0;
    address get_address() const { return {a}; }
    bool operator<(const endpoint& o) const { return a != o.a ? a < o.a : port < o.port; } };
} }
enum { DLT_PEER_LIFECYCLE_CONNECTING, DLT_PEER_LIFECYCLE_HANDSHAKING, DLT_PEER_LIFECYCLE_SYNCING,
       DLT_PEER_LIFECYCLE_ACTIVE, DLT_PEER_LIFECYCLE_DISCONNECTED, DLT_PEER_LIFECYCLE_BANNED };
struct dlt_peer_state {
    static constexpr uint32_t INITIAL_RECONNECT_BACKOFF_SEC = 30;
    fc::ip::endpoint endpoint; int lifecycle_state = DLT_PEER_LIFECYCLE_ACTIVE;
    fc::time_point state_entered_time, next_reconnect_attempt, disconnected_since, last_good_packet_time;
    std::string ban_reason; uint32_t ban_duration_sec = 0, reconnect_backoff_sec = 0;
    uint32_t spam_strikes = 0, malformed_strikes = 0;
};
struct dlt_soft_ban_message { uint32_t ban_duration_sec = 0; std::string reason; };
struct message { message(const dlt_soft_ban_message&) {} };
struct connection { void close() {} };
struct dlt_p2p_node {
    static constexpr uint32_t SPAM_STRIKE_THRESHOLD = 10, BAN_DURATION_SEC = 3600, BLOCKED_IP_DURATION_SEC = 3600;
    std::map<peer_id, dlt_peer_state> _peer_states;
    std::map<peer_id, std::shared_ptr<connection>> _connections;
    std::set<fc::ip::endpoint> _trusted_peers;
    std::map<uint32_t, fc::time_point> _blocked_ips;
    std::set<uint32_t> _reset_lifts_block;
    uint32_t _sync_stagnation_retries = 0;
    fc::time_point _isolation_detected_time;
    void send_message(peer_id, const message&) {}
    void block_incoming_ip(uint32_t ip, const std::string& reason, bool lifted_by_peer_reset = false);
    bool is_ip_blocked(uint32_t ip);
    void emergency_peer_reset();
    bool record_packet_result(peer_id peer, bool is_good, bool malformed = false);
    void soft_ban_peer(peer_id peer, const std::string& reason = "", bool block_ip = false);

    peer_id add(peer_id id, uint32_t ip) { _peer_states[id].endpoint = {ip, uint16_t(40000 + id)}; return id; }
    bool banned(peer_id id) { return _peer_states[id].lifecycle_state == DLT_PEER_LIFECYCLE_BANNED; }
};
METHODS
int main() {
    int bad = 0;
    auto check = [&](bool ok, const char* what) { if (!ok) { std::cerr << "FAIL: " << what << "\n"; ++bad; } };
    const uint32_t N = dlt_p2p_node::SPAM_STRIKE_THRESHOLD;
    {
        dlt_p2p_node n; n.add(1, 0x0a000001);
        for (uint32_t i = 0; i + 1 < N; ++i) n.record_packet_result(1, false, true);
        check(!n.banned(1) && !n.is_ip_blocked(0x0a000001), "threshold - 1 malformed packets: nothing yet");
        n.record_packet_result(1, false, true);
        check(n.banned(1) && n.is_ip_blocked(0x0a000001), "a full run of malformed packets bans and blocks the IP");
        fc::time_point::clock += dlt_p2p_node::BLOCKED_IP_DURATION_SEC;
        check(!n.is_ip_blocked(0x0a000001), "the block expires");
    }
    {
        dlt_p2p_node n; n.add(1, 0x0a000002);
        for (uint32_t i = 0; i < N; ++i) n.record_packet_result(1, false);
        check(n.banned(1) && !n.is_ip_blocked(0x0a000002), "fork-time strikes ban without an IP block");
    }
    {
        dlt_p2p_node n; n.add(1, 0x0a000003);
        n.record_packet_result(1, false);
        for (uint32_t i = 0; i + 1 < N; ++i) n.record_packet_result(1, false, true);
        check(n.banned(1) && !n.is_ip_blocked(0x0a000003), "one other strike in the run: no IP block");
    }
    {
        dlt_p2p_node n; n.add(1, 0x0a000004);
        for (uint32_t i = 0; i + 1 < N; ++i) n.record_packet_result(1, false, true);
        n.record_packet_result(1, true);
        n.record_packet_result(1, false, true);
        check(!n.banned(1) && !n.is_ip_blocked(0x0a000004), "a good packet restarts the run");
    }
    {
        dlt_p2p_node n; n.add(1, 0x0a000005); n.add(2, 0x0a000005);
        for (uint32_t i = 0; i < N; ++i) n.record_packet_result(1, false, true);
        check(n.banned(1) && !n.is_ip_blocked(0x0a000005), "an IP shared with another active peer is not blocked");
    }
    {
        dlt_p2p_node n; n.add(1, 0x0a000006); n._trusted_peers.insert(n._peer_states[1].endpoint);
        for (uint32_t i = 0; i < N; ++i) n.record_packet_result(1, false, true);
        check(!n.banned(1) && !n.is_ip_blocked(0x0a000006), "a trusted peer is neither banned nor blocked");
    }
    {
        dlt_p2p_node n; n.add(1, 0x0a000007);
        for (uint32_t i = 0; i < N; ++i) n.record_packet_result(1, false, true);
        check(n.is_ip_blocked(0x0a000007), "a healthy node behind the spammer's IP is refused while the block stands");
        n.block_incoming_ip(0x0a000008, "oversized message");
        n.emergency_peer_reset();
        check(!n.banned(1) && !n.is_ip_blocked(0x0a000007), "an isolated node's peer reset lifts the malformed-packet block: the shared IP is admitted again");
        check(n.is_ip_blocked(0x0a000008), "an oversized-message block survives the reset");
        fc::time_point::clock += dlt_p2p_node::BLOCKED_IP_DURATION_SEC;
        check(!n.is_ip_blocked(0x0a000008), "and still ends at its own time");
    }
    {
        dlt_p2p_node n; n.add(1, 0x0a000009);
        n.block_incoming_ip(0x0a000009, "oversized message");
        for (uint32_t i = 0; i < N; ++i) n.record_packet_result(1, false, true);
        n.emergency_peer_reset();
        check(n.is_ip_blocked(0x0a000009), "a malformed-packet block on top of an oversized one does not make it resettable");
    }
    {
        dlt_p2p_node n; n.add(1, 0x0a00000a);
        for (uint32_t i = 0; i < N; ++i) n.record_packet_result(1, false, true);
        fc::time_point::clock += dlt_p2p_node::BLOCKED_IP_DURATION_SEC;
        check(!n.is_ip_blocked(0x0a00000a), "expired");
        n.block_incoming_ip(0x0a00000a, "oversized message");
        n.emergency_peer_reset();
        check(n.is_ip_blocked(0x0a00000a), "an expired resettable block leaves nothing behind for a later oversized one");
    }
    if (bad) return 1;
    std::cout << "PASS: only a run of malformed packets blocks an IP\n";
}
""".replace('METHODS', methods)

with tempfile.TemporaryDirectory(prefix='viz-spam-ip-') as tmp:
    p = Path(tmp)
    (p / 'test.cpp').write_text(fixture)
    subprocess.run(['c++', '-std=c++17', '-O0', '-Wall', '-Wextra', '-Wno-unused-parameter',
                    str(p / 'test.cpp'), '-o', str(p / 'test')], check=True)
    sys.exit(subprocess.run([str(p / 'test')]).returncode)
