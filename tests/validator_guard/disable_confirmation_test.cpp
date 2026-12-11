// A present key after an auto-disable: restored by someone, or a disable that never landed?
//
// The periodic check reads the committed key, which stays set until the disable is in a block.
// Taking that for an operator's restore cleared the auto-disabled flag and its counter one
// check interval after every disable, so the next own block counted as disable 1 again and
// validator-guard-disable-max was never reached.
#define BOOST_TEST_MODULE validator_guard_disable_confirmation
#include <boost/test/unit_test.hpp>

#include <graphene/plugins/validator_guard/disable_confirmation.hpp>

using graphene::plugins::validator_guard::disable_confirmation;
using verdict = disable_confirmation::key_present;

BOOST_AUTO_TEST_CASE(a_key_never_disabled_reads_as_restored) {
    disable_confirmation c;
    BOOST_CHECK(c.on_key_present("a", 100) == verdict::restored);
}

BOOST_AUTO_TEST_CASE(an_unconfirmed_disable_is_in_flight_for_a_whole_check_interval) {
    disable_confirmation c;
    c.on_disable_sent("a", 130);              // sent at 100, expires at 130
    for (int64_t now = 100; now <= 130; now += 10) {   // every check until it expires
        BOOST_CHECK(c.on_key_present("a", now) == verdict::in_flight);
    }
}

BOOST_AUTO_TEST_CASE(a_resend_keeps_it_in_flight) {
    disable_confirmation c;
    c.on_disable_sent("a", 130);
    c.on_disable_sent("a", 190);              // the key was still live at our next block
    BOOST_CHECK(c.on_key_present("a", 150) == verdict::in_flight);
}

BOOST_AUTO_TEST_CASE(an_expired_disable_is_reported_once_and_is_not_a_restore) {
    disable_confirmation c;
    c.on_disable_sent("a", 130);
    BOOST_CHECK(c.on_key_present("a", 131) == verdict::expired);
    BOOST_CHECK(c.on_key_present("a", 132) == verdict::restored);   // nothing outstanding any more
}

BOOST_AUTO_TEST_CASE(a_landed_disable_followed_by_a_key_is_a_restore) {
    disable_confirmation c;
    c.on_disable_sent("a", 130);
    c.on_null_key("a");                       // seen null: it landed
    BOOST_CHECK(c.on_key_present("a", 110) == verdict::restored);
}

BOOST_AUTO_TEST_CASE(validators_are_tracked_separately) {
    disable_confirmation c;
    c.on_disable_sent("a", 130);
    BOOST_CHECK(c.on_key_present("b", 110) == verdict::restored);
    BOOST_CHECK(c.on_key_present("a", 110) == verdict::in_flight);
}
