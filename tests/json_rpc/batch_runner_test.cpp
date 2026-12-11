#define BOOST_TEST_MODULE json_rpc_batch_runner
#include <boost/test/unit_test.hpp>

#include <graphene/plugins/json_rpc/batch_runner.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

using graphene::plugins::json_rpc::batch_runner;

BOOST_AUTO_TEST_CASE(inline_answers_run_in_order_on_a_flat_stack) {
    // Deep enough to overflow any thread stack if each element nested inside the previous one.
    const std::size_t count = 2000000;
    std::size_t seen = 0;
    bool in_order = true, finished = false;
    std::size_t depth = 0, max_depth = 0;
    batch_runner::run(count,
        [&](std::size_t i, std::function<void()> done) {
            max_depth = std::max(max_depth, ++depth);
            in_order = in_order && i == seen;
            ++seen;
            done();
            --depth;
        },
        [&] { finished = true; });
    BOOST_CHECK(finished);
    BOOST_CHECK(in_order);
    BOOST_CHECK_EQUAL(seen, count);
    BOOST_CHECK_EQUAL(max_depth, 1u);
}

BOOST_AUTO_TEST_CASE(a_late_answer_resumes_the_batch) {
    std::vector<std::size_t> order;
    std::function<void()> held;
    bool finished = false;
    batch_runner::run(4,
        [&](std::size_t i, std::function<void()> done) {
            order.push_back(i);
            if (i == 1) held = std::move(done); else done();
        },
        [&] { finished = true; });
    BOOST_CHECK_EQUAL(order.size(), 2u);
    BOOST_CHECK(!finished);
    held();
    BOOST_CHECK_EQUAL(order.size(), 4u);
    BOOST_CHECK(finished);
}

BOOST_AUTO_TEST_CASE(answers_from_another_thread_lose_no_element) {
    const std::size_t count = 5000;
    std::atomic<std::size_t> seen{0};
    std::atomic<bool> finished{false};
    batch_runner::run(count,
        [&](std::size_t, std::function<void()> done) {
            ++seen;
            std::thread(std::move(done)).detach();   // races with the loop unwinding from this call
        },
        [&] { finished = true; });
    for (int i = 0; i < 3000 && !finished; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    BOOST_CHECK(finished);
    BOOST_CHECK_EQUAL(seen.load(), count);
}

BOOST_AUTO_TEST_CASE(an_empty_batch_finishes) {
    bool finished = false;
    batch_runner::run(0, [](std::size_t, std::function<void()>) { BOOST_FAIL("nothing to dispatch"); },
                      [&] { finished = true; });
    BOOST_CHECK(finished);
}
