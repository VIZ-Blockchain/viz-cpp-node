#!/usr/bin/env python3
"""Paused-block queue: one drain owns it, and a drain that stops early keeps the rest.

Accepting a block yields, and the resume fiber and the periodic task both drain the
queue. This compiles the production drain_paused_block_queue() and requeue_paused_tail()
against a stub node whose accept runs a hook while it "yields", and checks: a second
drain started from inside the first returns at once; blocks queued meanwhile are applied
by the owner; a re-pause and a deferred resize keep the unprocessed tail (ahead of
anything queued meanwhile, within the queue cap); the catch-up flag is not cleared by
another fiber while the owner still holds blocks in its local batch.

Run: python3 tests/p2p/test_paused_queue_drain.py [--baseline]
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
drain = method(source, 'void dlt_p2p_node::drain_paused_block_queue(')
SIG = 'void dlt_p2p_node::requeue_paused_tail('
requeue = method(source, SIG) if SIG in source else ''
SIG = 'bool dlt_p2p_node::clear_catchup_after_pause_if_caught_up('
caught_up = method(source, SIG) if SIG in source else ''
SIG = 'void dlt_p2p_node::clear_catchup_after_pause_on_forward('
on_forward = method(source, SIG) if SIG in source else ''
if '--baseline' not in sys.argv:
    # The FORWARD transition must go through that check and nothing else may lower the flag there.
    forward = method(source, 'void dlt_p2p_node::transition_to_forward(')
    if 'clear_catchup_after_pause_on_forward();' not in forward or re.search(r'_catchup_after_pause\s*(=|\.store|\.exchange)', forward):
        sys.exit('FAIL: transition_to_forward() lowers _catchup_after_pause without the paused-block checks')

fixture = r'''
#include <algorithm>
#include <atomic>
#include <map>
#include <cstdint>
#include <functional>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>
#define ilog(...) ((void)0)
#define wlog(...) ((void)0)
#define DLT_LOG_GREEN ""
#define DLT_LOG_BWHITE ""
#define DLT_LOG_RESET ""
namespace fc { struct time_point { static time_point now() { return {}; } }; }
namespace graphene { namespace protocol {
struct signed_block { uint32_t n; std::vector<int> transactions; std::string validator;
    uint32_t block_num() const { return n; } };
} namespace network { struct deferred_resize_exception {}; } }
enum class dlt_block_accept_result { ACCEPTED, ALREADY_KNOWN };
enum { DLT_PEER_LIFECYCLE_ACTIVE, DLT_PEER_LIFECYCLE_SYNCING };
struct peer_state { int lifecycle_state; uint32_t peer_head_num; };
struct dlt_p2p_node {
    static constexpr size_t PAUSED_QUEUE_MAX = 8;
    std::vector<graphene::protocol::signed_block> _paused_block_queue;
    bool _paused_queue_draining = false;
    bool _block_processing_paused = false;
    fc::time_point _last_block_received_time, _last_network_block_time;
    std::vector<uint32_t> applied;
    std::function<void(uint32_t)> hook;   // runs while accept "yields"
    dlt_block_accept_result call_accept_block(const graphene::protocol::signed_block& b, bool) {
        if (hook) hook(b.n);
        applied.push_back(b.n);
        return dlt_block_accept_result::ACCEPTED;
    }
    void on_block_applied(const graphene::protocol::signed_block&, bool) {}
    std::atomic<bool> _catchup_after_pause{true};
    std::map<int, peer_state> _peer_states;
    dlt_p2p_node* _delegate = this;
    uint32_t get_head_block_num() const { return applied.empty() ? 0 : applied.back(); }
    bool clear_catchup_after_pause_if_caught_up();
    void clear_catchup_after_pause_on_forward();
    void drain_paused_block_queue();
    void requeue_paused_tail(std::vector<graphene::protocol::signed_block>& batch, size_t from);
};
DRAIN
REQUEUE
CAUGHT_UP
using B = graphene::protocol::signed_block;
static std::vector<uint32_t> nums(const std::vector<B>& q) { std::vector<uint32_t> r; for (auto& b : q) r.push_back(b.n); return r; }
static void fill(dlt_p2p_node& n, std::vector<uint32_t> v) { for (auto x : v) n._paused_block_queue.push_back({x, {}, ""}); }
int main() {
    int bad = 0;
    auto check = [&](bool ok, const char* what) { if (!ok) { std::cerr << "FAIL: " << what << "\n"; ++bad; } };
    using V = std::vector<uint32_t>;

    { dlt_p2p_node n; fill(n, {3, 1, 2}); n.drain_paused_block_queue();
      check(n.applied == V({1, 2, 3}) && n._paused_block_queue.empty(), "plain drain applies in chain order"); }

    { dlt_p2p_node n; fill(n, {1, 2, 3});
      n.hook = [&](uint32_t b) { if (b == 1) { n.drain_paused_block_queue(); } };
      n.drain_paused_block_queue();
      check(n.applied == V({1, 2, 3}) && n._paused_block_queue.empty(),
            "a second drain during the first returns at once (no block applied twice)"); }

    { dlt_p2p_node n; fill(n, {1, 2, 3});
      n.hook = [&](uint32_t b) { if (b == 1) { fill(n, {9}); n.drain_paused_block_queue(); } };
      n.drain_paused_block_queue();
      check(n.applied == V({1, 2, 3, 9}) && n._paused_block_queue.empty(),
            "a block queued while the owner drains is applied by the owner"); }

    { dlt_p2p_node n; fill(n, {1, 2, 3, 4});
      n.hook = [&](uint32_t b) { if (b == 2) { n._block_processing_paused = true; fill(n, {7}); } };
      n.drain_paused_block_queue();
      check(n.applied == V({1, 2}) && nums(n._paused_block_queue) == V({3, 4, 7}),
            "a re-pause keeps the unprocessed tail ahead of blocks queued meanwhile"); }

    { dlt_p2p_node n; fill(n, {1, 2, 3});
      n.hook = [&](uint32_t b) { if (b == 2) throw graphene::network::deferred_resize_exception(); };
      n.drain_paused_block_queue();
      check(n.applied == V({1}) && nums(n._paused_block_queue) == V({2, 3}),
            "a deferred resize keeps the block it stopped on and the tail");
      n.hook = nullptr; n.drain_paused_block_queue();
      check(n.applied == V({1, 2, 3}) && n._paused_block_queue.empty(), "the next drain applies them"); }

    { dlt_p2p_node n; fill(n, {1, 2, 3, 4, 5, 6});
      n.hook = [&](uint32_t b) { if (b == 1) { n._block_processing_paused = true; fill(n, {20, 21, 10, 11}); } };
      n.drain_paused_block_queue();
      check(nums(n._paused_block_queue) == V({2, 3, 4, 5, 6, 10, 11, 20}),
            "over the cap the lowest heights are kept"); }

    { dlt_p2p_node n; fill(n, {1, 2, 3});
      bool cleared_mid_drain = true;
      // The periodic task runs while the owner yields in block 1: the shared queue is empty.
      n.hook = [&](uint32_t b) { if (b == 1) { n.drain_paused_block_queue();
                                               cleared_mid_drain = n.clear_catchup_after_pause_if_caught_up(); }
                                 if (b == 3) throw graphene::network::deferred_resize_exception(); };
      n.drain_paused_block_queue();
      check(!cleared_mid_drain && n._catchup_after_pause, "another fiber does not clear the flag while a drain is in flight");
      check(!n.clear_catchup_after_pause_if_caught_up() && n._catchup_after_pause && nums(n._paused_block_queue) == V({3}),
            "the flag stays set while a requeued tail waits");
      n.hook = nullptr; n.drain_paused_block_queue();
      check(n.clear_catchup_after_pause_if_caught_up() && !n._catchup_after_pause, "it clears once the tail is drained"); }

    { dlt_p2p_node n; n._peer_states[1] = {DLT_PEER_LIFECYCLE_ACTIVE, 5};
      check(!n.clear_catchup_after_pause_if_caught_up() && n._catchup_after_pause, "a peer ahead keeps the flag set"); }

    // The ordinary FORWARD transition while the owner yields in block 1, then a deferred resize.
    { dlt_p2p_node n; fill(n, {1, 2, 3});
      bool up_mid_drain = false;
      n.hook = [&](uint32_t b) { if (b == 1) { n.clear_catchup_after_pause_on_forward(); up_mid_drain = n._catchup_after_pause; }
                                 if (b == 3) throw graphene::network::deferred_resize_exception(); };
      n.drain_paused_block_queue();
      check(up_mid_drain, "FORWARD during an active drain leaves the flag set");
      n.clear_catchup_after_pause_on_forward();
      check(n._catchup_after_pause && nums(n._paused_block_queue) == V({3}), "FORWARD with a requeued tail leaves the flag set");
      n.hook = nullptr; n.drain_paused_block_queue();
      n.clear_catchup_after_pause_on_forward();
      check(!n._catchup_after_pause && n.applied == V({1, 2, 3}), "FORWARD clears it once the tail is applied"); }

    { dlt_p2p_node n; n._peer_states[1] = {DLT_PEER_LIFECYCLE_ACTIVE, 5};
      n.clear_catchup_after_pause_on_forward();
      check(!n._catchup_after_pause, "FORWARD with nothing paused clears the flag as before, whatever peers report"); }

    if (bad) return 1;
    std::cout << "PASS: one drain owns the paused queue; a stopped drain keeps its tail\n";
}
'''.replace('DRAIN', drain).replace('REQUEUE', requeue).replace('CAUGHT_UP', caught_up + on_forward)

with tempfile.TemporaryDirectory(prefix='viz-paused-drain-') as tmp:
    p = Path(tmp)
    (p / 'test.cpp').write_text(fixture)
    r = subprocess.run(['c++', '-std=c++17', '-O0', '-Wall', '-Wextra', '-Wno-unused-parameter',
                        str(p / 'test.cpp'), '-o', str(p / 'test')])
    if r.returncode:
        sys.exit('FAIL: the drain does not compile against the fixture (missing owner/requeue/caught-up check?)')
    sys.exit(subprocess.run([str(p / 'test')]).returncode)
