#define BOOST_TEST_MODULE database_api_block_subscriptions
#include <boost/test/unit_test.hpp>

#include <graphene/plugins/database_api/block_subscriptions.hpp>

#include <boost/signals2/signal.hpp>

#include <atomic>
#include <stdexcept>
#include <thread>

using graphene::plugins::database_api::block_subscriptions;
using signal_type = boost::signals2::signal<void(const int &)>;

namespace {
// Delivers a block from inside connect, i.e. before add() has stored the connection: the
// earliest a real applied_block can reach a slot registered from another thread.
struct eager_signal {
    signal_type sig;
    template<typename Slot>
    boost::signals2::connection connect_extended(Slot slot) {
        auto c = sig.connect_extended(slot);
        sig(1);
        return c;
    }
};
}  // namespace

BOOST_AUTO_TEST_CASE(a_live_subscription_gets_every_block) {
    signal_type sig;
    block_subscriptions<int> subs;
    int a = 0, b = 0;
    subs.add(sig, [&](const int &) { ++a; });
    subs.add(sig, [&](const int &) { ++b; });
    sig(1);
    sig(2);
    subs.clear_retired();
    BOOST_CHECK_EQUAL(a, 2);
    BOOST_CHECK_EQUAL(b, 2);
    BOOST_CHECK_EQUAL(subs.active_count(), 2u);
}

BOOST_AUTO_TEST_CASE(a_failed_delivery_retires_the_subscription_once) {
    signal_type sig;
    block_subscriptions<int> subs;
    int calls = 0;
    subs.add(sig, [&](const int &) { ++calls; throw std::runtime_error("connection closed"); });
    sig(1);
    sig(2);   // disconnected by the first failure: not called again, not retired twice
    BOOST_CHECK_EQUAL(calls, 1);
    BOOST_CHECK_EQUAL(sig.num_slots(), 0u);
    subs.clear_retired();
    BOOST_CHECK_EQUAL(subs.active_count(), 0u);
    subs.clear_retired();   // a second clear finds nothing to erase
    BOOST_CHECK_EQUAL(subs.active_count(), 0u);
}

BOOST_AUTO_TEST_CASE(a_failure_before_add_returns_still_disconnects) {
    eager_signal sig;
    block_subscriptions<int> subs;
    int calls = 0;
    subs.add(sig, [&](const int &) { ++calls; throw std::runtime_error("connection closed"); });
    BOOST_CHECK_EQUAL(calls, 1);
    BOOST_CHECK_EQUAL(sig.sig.num_slots(), 0u);   // the slot used its own connection
    sig.sig(2);
    BOOST_CHECK_EQUAL(calls, 1);
    subs.clear_retired();
    BOOST_CHECK_EQUAL(subs.active_count(), 0u);
}

BOOST_AUTO_TEST_CASE(registration_and_retirement_race_without_loss) {
    signal_type sig;
    block_subscriptions<int> subs;
    const int n = 2000;
    std::atomic<int> calls{0};
    std::atomic<bool> stop{false};
    std::thread blocks([&] {
        while (!stop) {
            sig(1);
            subs.clear_retired();
        }
    });
    for (int i = 0; i < n; ++i) {
        subs.add(sig, [&](const int &) { ++calls; throw std::runtime_error("gone"); });
    }
    stop = true;
    blocks.join();
    sig(2);   // the last ones registered after the final block of the loop
    subs.clear_retired();
    BOOST_CHECK_EQUAL(calls.load(), n);   // each failed exactly once
    BOOST_CHECK_EQUAL(sig.num_slots(), 0u);
    BOOST_CHECK_EQUAL(subs.active_count(), 0u);
}

BOOST_AUTO_TEST_CASE(an_owner_holds_one_live_subscription) {
    signal_type sig;
    block_subscriptions<int> subs;
    auto con = std::make_shared<int>(0), other = std::make_shared<int>(0);
    bool closed = false;
    int extra = 0;
    BOOST_CHECK(subs.add(sig, [&](const int &) { if (closed) throw std::runtime_error("connection closed"); }, con));
    BOOST_CHECK(!subs.add(sig, [&](const int &) { ++extra; }, con));
    BOOST_CHECK(subs.add(sig, [](const int &) {}, other));   // another connection is not affected
    BOOST_CHECK_EQUAL(subs.active_count(), 2u);
    sig(1);
    BOOST_CHECK_EQUAL(extra, 0);   // the refused one was never connected

    closed = true;
    sig(2);   // the first one fails and is retired: its owner may subscribe again, even before the sweep
    BOOST_CHECK(subs.add(sig, [](const int &) {}, con));
    subs.clear_retired();
    BOOST_CHECK_EQUAL(subs.active_count(), 2u);
}

BOOST_AUTO_TEST_CASE(a_subscription_without_an_owner_is_not_limited) {
    signal_type sig;
    block_subscriptions<int> subs;
    BOOST_CHECK(subs.add(sig, [](const int &) {}));
    BOOST_CHECK(subs.add(sig, [](const int &) {}));
    std::weak_ptr<void> gone = std::make_shared<int>(0);   // expired: no connection to count against
    BOOST_CHECK(subs.add(sig, [](const int &) {}, gone));
    BOOST_CHECK(subs.add(sig, [](const int &) {}, gone));
    BOOST_CHECK_EQUAL(subs.active_count(), 4u);
}
