#define BOOST_TEST_MODULE chain_dlt_block_log_truncate
#include <boost/test/unit_test.hpp>
#include <graphene/chain/dlt_block_log.hpp>
#include <fc/filesystem.hpp>

#include <atomic>
#include <chrono>
#include <fstream>
#include <iterator>
#include <thread>

using graphene::chain::dlt_block_log;
using graphene::protocol::signed_block;

namespace {
std::string contents(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    BOOST_REQUIRE(input.is_open());
    return std::string(std::istreambuf_iterator<char>(input), {});
}
}

BOOST_AUTO_TEST_CASE(kept_suffix_matches_normal_append_after_reopen) {
    fc::temp_directory dir;
    const auto path = dir.path() / "full";
    const auto expected_path = dir.path() / "suffix";
    dlt_block_log log, expected;
    log.open(path);
    expected.open(expected_path);

    signed_block block;
    for (uint32_t height = 1; height <= 8; ++height) {
        block.timestamp = fc::time_point_sec(1700000000 + height);
        block.transactions.resize(height % 3);
        log.append(block);
        if (height >= 4) expected.append(block);
        block.previous = block.id();
    }
    log.truncate_before(4);
    log.close();
    expected.close();
    for (const std::string ext : {"", ".index"})
        BOOST_CHECK(contents(path.string() + ext) == contents(expected_path.string() + ext));

    log.open(path);
    BOOST_CHECK_EQUAL(log.start_block_num(), 4u);
    BOOST_CHECK(!log.read_block_by_num(3).valid());
    BOOST_REQUIRE(log.read_block_by_num(4).valid());
    BOOST_CHECK(log.read_block_by_num(8)->id() == block.previous);
    log.truncate_before(4);
    log.truncate_before(9);
    BOOST_CHECK_EQUAL(log.num_blocks(), 5u);
    log.truncate_before(8);
    BOOST_CHECK_EQUAL(log.num_blocks(), 1u);
    log.append(block);
    log.close();
    log.open(path);
    BOOST_CHECK_EQUAL(log.start_block_num(), 8u);
    BOOST_CHECK_EQUAL(log.head_block_num(), 9u);
    BOOST_CHECK(log.read_block_by_num(9)->id() == block.id());
}

// 29.12.2026: truncate_before() now rewrites the retained suffix in bounded slices and
// releases the log mutex between slices, so a concurrent append (LIB advance on every
// applied block) only waits one slice instead of the whole rewrite. The blocks appended
// while the rewrite is in progress must survive the swap: the rewrite chases the head
// and copies everything up to the head it sees after re-locking.
BOOST_AUTO_TEST_CASE(concurrent_appends_during_truncate_are_preserved) {
    fc::temp_directory dir;
    const auto path = dir.path() / "rolling";
    dlt_block_log log;
    log.open(path);

    const uint32_t total = 40000;  // > 2 slices of 16384 blocks -> several lock releases
    signed_block block;
    for (uint32_t height = 1; height <= total; ++height) {
        block.timestamp = fc::time_point_sec(1700000000 + height);
        log.append(block);
        block.previous = block.id();
    }

    std::atomic<bool> stop{false};
    std::atomic<uint32_t> written{total};
    std::thread writer([&]() {
        signed_block b = block;
        while (!stop.load()) {
            const uint32_t height = written.load() + 1;
            b.timestamp = fc::time_point_sec(1700000000 + height);
            log.append(b);
            b.previous = b.id();
            written.store(height);
            std::this_thread::sleep_for(std::chrono::microseconds(300));
        }
    });

    log.truncate_before(4);
    stop.store(true);
    writer.join();

    const uint32_t last = written.load();
    BOOST_REQUIRE_GT(last, total);  // the writer really ran during the rewrite
    BOOST_CHECK_EQUAL(log.start_block_num(), 4u);
    BOOST_CHECK_EQUAL(log.head_block_num(), last);
    BOOST_CHECK_EQUAL(log.num_blocks(), last - 4 + 1);
    for (uint32_t n = 4; n <= last; n += (n < 200 ? 1 : 97)) {
        auto b = log.read_block_by_num(n);
        BOOST_REQUIRE(b.valid());
        BOOST_CHECK_EQUAL(b->block_num(), n);
    }
    BOOST_REQUIRE(log.read_block_by_num(last).valid());

    // The result must be an ordinary log: reopen and keep appending after it.
    log.close();
    log.open(path);
    BOOST_CHECK_EQUAL(log.start_block_num(), 4u);
    BOOST_CHECK_EQUAL(log.head_block_num(), last);
    auto last_block = log.read_block_by_num(last);
    BOOST_REQUIRE(last_block.valid());
    signed_block next = *last_block;
    next.previous = last_block->id();
    next.timestamp = fc::time_point_sec(1700000000 + last + 1);
    log.append(next);
    BOOST_CHECK_EQUAL(log.head_block_num(), last + 1);
    BOOST_REQUIRE(log.read_block_by_num(last + 1).valid());
}
