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

BOOST_AUTO_TEST_CASE(an_expired_disable_is_never_read_as_a_restore) {
    disable_confirmation c;
    BOOST_CHECK_EQUAL(c.on_disable_sent("a", 130), 1u);
    for (int64_t now = 131; now <= 100000; now = now * 3) {   // the check that sees it expire, and every later one
        BOOST_CHECK(c.on_key_present("a", now) == verdict::expired);
        BOOST_CHECK(!c.is_disabled("a"));        // a new streak is a new disable
        BOOST_CHECK_EQUAL(c.count("a"), 1u);     // nobody restored anything
    }
}

// The guard's counter across check intervals, as check_and_restore_internal() drives it.
BOOST_AUTO_TEST_CASE(lone_fork_episodes_add_up_across_checks) {
    disable_confirmation c;
    int64_t now = 1000;
    for (uint32_t episode = 1; episode <= 3; ++episode) {
        BOOST_CHECK_EQUAL(c.on_disable_sent("a", now + 30), episode);
        BOOST_CHECK_EQUAL(c.on_disable_sent("a", now + 31), episode);   // re-sent at the next own block: the same disable
        BOOST_CHECK(c.on_key_present("a", now + 20) == verdict::in_flight);
        BOOST_CHECK(c.is_disabled("a"));
        for (int i = 0; i < 5; ++i) {            // five more checks, a minute apart, key still present
            now += 60;
            BOOST_CHECK(c.on_key_present("a", now) == verdict::expired);
            BOOST_CHECK_EQUAL(c.count("a"), episode);
        }
    }
    BOOST_CHECK_EQUAL(c.count("a"), 3u);         // reaches validator-guard-disable-max = 3
}

BOOST_AUTO_TEST_CASE(a_null_key_after_an_expired_disable_makes_the_next_present_key_a_restore) {
    disable_confirmation c;
    c.on_disable_sent("a", 130);
    BOOST_CHECK(c.on_key_present("a", 200) == verdict::expired);
    c.on_disable_sent("a", 330);                 // a second episode; this one lands
    c.on_null_key("a");
    BOOST_CHECK(c.is_disabled("a"));
    BOOST_CHECK_EQUAL(c.count("a"), 2u);         // what the limit is compared with while the key is null
    BOOST_CHECK(c.on_key_present("a", 400) == verdict::restored);   // an operator, or the guard below the limit
    BOOST_CHECK(!c.is_disabled("a"));
    BOOST_CHECK_EQUAL(c.count("a"), 0u);
    BOOST_CHECK(c.on_key_present("a", 460) == verdict::restored);
}

BOOST_AUTO_TEST_CASE(the_guards_own_restore_keeps_the_count) {
    disable_confirmation c;
    c.on_disable_sent("a", 130);
    c.on_null_key("a");
    c.on_auto_restore("a");                      // count below the limit: the guard restores
    BOOST_CHECK(!c.is_disabled("a"));
    BOOST_CHECK_EQUAL(c.count("a"), 1u);         // until the key is seen back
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
