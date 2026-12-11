#define BOOST_TEST_MODULE network_broadcast_confirmation_callbacks
#include <boost/test/unit_test.hpp>
#include <graphene/plugins/network_broadcast_api/confirmation_callbacks.hpp>

#include <functional>
#include <stdexcept>
#include <string>

namespace {
    using callbacks = graphene::plugins::network_broadcast_api::confirmation_callbacks<
        int, int, std::string>;

    struct fixture {
        callbacks cbs;
        std::string log;

        /// A request whose acceptance is still running.
        callbacks::registration add_pending(int id, int expiration, const std::string &who) {
            return cbs.add(id, expiration, [this, who](const std::string &what) { log += who + what + " "; });
        }
        /// A request the node has accepted.
        callbacks::registration add(int id, int expiration, const std::string &who) {
            const auto r = add_pending(id, expiration, who);
            accept(r);
            return r;
        }
        /// What the owner does: collect under its lock, answer after releasing it.
        int failures = 0;
        void run(const callbacks::answers &answers) {
            callbacks::run(answers, [this] { ++failures; });
        }
        void accept(callbacks::registration r) {
            callbacks::answers out;
            cbs.accept(r, out);
            run(out);
        }
        void confirm(int id) {
            callbacks::answers out;
            cbs.confirm(id, "+", out);
            run(out);
        }
        void expire(int now) {
            callbacks::answers out;
            cbs.expire(now, [](int) { return std::string("-"); }, out);
            run(out);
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

// PR #307 review: a block may carry the ID while the request is still being accepted. The
// request is not answered until its own outcome is known.
BOOST_FIXTURE_TEST_CASE(confirmation_before_acceptance_is_delivered_on_acceptance, fixture) {
    const auto r = add_pending(7, 100, "a");
    confirm(7);
    BOOST_CHECK_EQUAL(log, "");

    accept(r);
    BOOST_CHECK_EQUAL(log, "a+ ");
    BOOST_CHECK(cbs.empty());
}

BOOST_FIXTURE_TEST_CASE(confirmation_before_rejection_is_never_delivered, fixture) {
    add(7, 100, "a");
    const auto r = add_pending(7, 100, "b");
    confirm(7);
    BOOST_CHECK_EQUAL(log, "a+ ");

    cbs.remove(r);
    accept(r);
    confirm(7);
    expire(101);
    BOOST_CHECK_EQUAL(log, "a+ ");
    BOOST_CHECK(cbs.empty());
}

BOOST_FIXTURE_TEST_CASE(expiration_before_acceptance_waits_for_the_outcome_too, fixture) {
    const auto accepted = add_pending(7, 100, "a");
    const auto rejected = add_pending(8, 100, "b");
    expire(101);
    expire(102);
    BOOST_CHECK_EQUAL(log, "");

    accept(accepted);
    cbs.remove(rejected);
    BOOST_CHECK_EQUAL(log, "a- ");
    BOOST_CHECK(cbs.empty());
}

// The first result seen while pending is the one delivered.
BOOST_FIXTURE_TEST_CASE(pending_registration_keeps_its_confirmation_past_expiration, fixture) {
    const auto r = add_pending(7, 100, "a");
    confirm(7);
    expire(101);

    accept(r);
    BOOST_CHECK_EQUAL(log, "a+ ");
    BOOST_CHECK(cbs.empty());
}

// An answer may start the next request of a JSON-RPC batch, which registers here under the
// owner's lock: the registry must hand the answers back instead of calling them.
BOOST_FIXTURE_TEST_CASE(answers_are_handed_back_not_called, fixture) {
    add(7, 100, "a");
    const auto held = add_pending(8, 100, "b");
    add(9, 50, "c");

    callbacks::answers out;
    cbs.confirm(7, "+", out);
    cbs.confirm(8, "+", out);
    cbs.accept(held, out);
    cbs.expire(60, [](int) { return std::string("-"); }, out);
    BOOST_CHECK_EQUAL(log, "");
    BOOST_CHECK(cbs.empty());

    run(out);
    BOOST_CHECK_EQUAL(log, "a+ b+ c- ");
}

// PR #314 review: the registrations are removed when the answers are collected, so a send that
// throws on a closed connection must not drop the answers queued behind it.
BOOST_FIXTURE_TEST_CASE(a_failed_answer_does_not_cost_the_others_theirs, fixture) {
    add(7, 100, "a");
    const auto closed = cbs.add(8, 100, [](const std::string &) { throw std::runtime_error("connection closed"); });
    accept(closed);
    add(9, 100, "c");
    add(10, 50, "d");

    callbacks::answers out;
    cbs.confirm(7, "+", out);
    cbs.confirm(8, "+", out);
    cbs.confirm(9, "+", out);
    cbs.expire(60, [](int) { return std::string("-"); }, out);
    BOOST_CHECK(cbs.empty());

    run(out);
    BOOST_CHECK_EQUAL(log, "a+ c+ d- ");
    BOOST_CHECK_EQUAL(failures, 1);
}
