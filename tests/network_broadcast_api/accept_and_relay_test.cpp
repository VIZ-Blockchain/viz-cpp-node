#define BOOST_TEST_MODULE network_broadcast_accept_relay
#include <boost/test/unit_test.hpp>
#include <graphene/plugins/network_broadcast_api/accept_and_relay.hpp>

#include <stdexcept>

using graphene::plugins::network_broadcast_api::accept_and_relay;

namespace {
    struct outcome { bool threw; bool relayed; };

    outcome run(bool accept_fails, bool known) {
        outcome o{false, false};
        try {
            accept_and_relay(
                [&] { if (accept_fails) throw std::runtime_error("rejected"); },
                [&] { return known; },
                [&] { o.relayed = true; });
        } catch (const std::runtime_error &) {
            o.threw = true;
        }
        return o;
    }
}

BOOST_AUTO_TEST_CASE(accepted_transaction_is_relayed) {
    const auto o = run(false, false);
    BOOST_CHECK(!o.threw && o.relayed);
}

// Issue #300: a negative transfer, a missing authority and the like came back as success.
BOOST_AUTO_TEST_CASE(rejected_transaction_reaches_the_caller_and_is_not_relayed) {
    const auto o = run(true, false);
    BOOST_CHECK(o.threw && !o.relayed);
}

// 695c5582: the node already holds it (duplicate), so peers must still get it.
BOOST_AUTO_TEST_CASE(duplicate_of_a_known_transaction_is_still_relayed) {
    const auto o = run(true, true);
    BOOST_CHECK(!o.threw && o.relayed);
}
