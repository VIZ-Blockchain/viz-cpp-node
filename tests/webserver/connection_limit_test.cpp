#define BOOST_TEST_MODULE webserver_connection_limit
#include <boost/test/unit_test.hpp>
#include <graphene/plugins/webserver/connection_limit.hpp>

#include <atomic>
#include <thread>
#include <vector>

using handle = std::weak_ptr<void>;
using limit_type = graphene::plugins::webserver::detail::connection_limit<handle>;

namespace {
std::shared_ptr<void> con() { return std::make_shared<int>(0); }
}

BOOST_AUTO_TEST_CASE(an_ip_holds_at_most_max_connections) {
    limit_type limit;
    auto a = con(), b = con(), c = con(), other = con();
    BOOST_CHECK(limit.open(a, "10.0.0.1", 2));
    BOOST_CHECK(limit.open(b, "10.0.0.1", 2));
    BOOST_CHECK(!limit.open(c, "10.0.0.1", 2));        // max + 1
    BOOST_CHECK(limit.open(other, "10.0.0.2", 2));     // another client is not affected
    BOOST_CHECK_EQUAL(limit.open_count("10.0.0.1"), 2u);

    limit.close(c);                                    // a refused connection fails: nothing to release
    BOOST_CHECK_EQUAL(limit.open_count("10.0.0.1"), 2u);
    limit.close(a);
    limit.close(a);                                    // close and fail both reported: released once
    BOOST_CHECK_EQUAL(limit.open_count("10.0.0.1"), 1u);
    BOOST_CHECK(limit.open(c, "10.0.0.1", 2));         // the freed slot is usable
}

BOOST_AUTO_TEST_CASE(nothing_is_kept_for_an_ip_without_connections) {
    limit_type limit;
    auto a = con();
    BOOST_CHECK(!limit.open(a, "10.0.0.1", 0));
    BOOST_CHECK(limit.open(a, "10.0.0.1", 1));
    BOOST_CHECK(limit.open(a, "10.0.0.1", 1));         // the same connection is counted once
    BOOST_CHECK_EQUAL(limit.open_count("10.0.0.1"), 1u);
    limit.close(a);
    BOOST_CHECK_EQUAL(limit.open_count("10.0.0.1"), 0u);
}

BOOST_AUTO_TEST_CASE(parallel_opens_admit_exactly_max) {
    limit_type limit;
    std::vector<std::shared_ptr<void>> cons;
    for (int i = 0; i < 400; ++i) cons.push_back(con());
    std::atomic<int> admitted{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            for (int i = t; i < 400; i += 8) if (limit.open(cons[i], "10.0.0.1", 50)) ++admitted;
        });
    }
    for (auto &th : threads) th.join();
    BOOST_CHECK_EQUAL(admitted.load(), 50);
    for (auto &c : cons) limit.close(c);
    BOOST_CHECK_EQUAL(limit.open_count("10.0.0.1"), 0u);
}
