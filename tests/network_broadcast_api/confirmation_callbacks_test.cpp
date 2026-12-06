#define BOOST_TEST_MODULE network_broadcast_confirmation_callbacks
#include <boost/test/unit_test.hpp>
#include <graphene/plugins/network_broadcast_api/confirmation_callbacks.hpp>

#include <functional>
#include <string>

namespace {
    using callbacks = graphene::plugins::network_broadcast_api::confirmation_callbacks<
        int, int, std::function<void(const std::string &)> >;

    struct fixture {
        callbacks cbs;
        std::string log;

        callbacks::registration add(int id, int expiration, const std::string &who) {
            return cbs.add(id, expiration, [this, who](const std::string &what) { log += who + what + " "; });
        }
        void confirm(int id) {
            cbs.confirm(id, [](const std::function<void(const std::string &)> &cb) { cb("+"); });
        }
        void expire(int now) {
            cbs.expire(now, [](int, const std::function<void(const std::string &)> &cb) { cb("-"); });
        }
    };
}

// PR #307 review: the second request for an ID replaced the first one's callback, and its
// rejection then erased whatever was registered under that ID.
BOOST_FIXTURE_TEST_CASE(pending_confirmation_survives_another_requests_rejection, fixture) {
    add(7, 100, "a");
    const auto rejected = add(7, 100, "b");
    cbs.remove(rejected);

    confirm(7);
    BOOST_CHECK_EQUAL(log, "a+ ");
    BOOST_CHECK(cbs.empty());
}

BOOST_FIXTURE_TEST_CASE(removed_registration_leaves_no_expiration_behind, fixture) {
    add(7, 100, "a");
    cbs.remove(add(7, 50, "b"));

    expire(60);
    BOOST_CHECK_EQUAL(log, "");
    expire(101);
    BOOST_CHECK_EQUAL(log, "a- ");
    BOOST_CHECK(cbs.empty());
}

BOOST_FIXTURE_TEST_CASE(every_request_for_the_same_id_is_confirmed_once, fixture) {
    add(7, 100, "a");
    add(7, 100, "b");
    add(8, 100, "c");

    confirm(7);
    BOOST_CHECK_EQUAL(log, "a+ b+ ");
    expire(101);
    BOOST_CHECK_EQUAL(log, "a+ b+ c- ");
}

// Same boundary as before: a transaction expiring at the block's timestamp is not expired yet.
BOOST_FIXTURE_TEST_CASE(expiration_is_strictly_before_now, fixture) {
    add(7, 100, "a");
    expire(100);
    BOOST_CHECK_EQUAL(log, "");
}

// The failing call may lose the race with the block that confirms its ID.
BOOST_FIXTURE_TEST_CASE(removing_a_confirmed_registration_is_a_no_op, fixture) {
    const auto r = add(7, 100, "a");
    add(8, 100, "b");
    confirm(7);
    cbs.remove(r);

    confirm(8);
    BOOST_CHECK_EQUAL(log, "a+ b+ ");
}
