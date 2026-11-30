#define BOOST_TEST_MODULE chain_dlt_block_log_truncate
#include <boost/test/unit_test.hpp>
#include <graphene/chain/dlt_block_log.hpp>
#include <fc/filesystem.hpp>

#include <fstream>
#include <iterator>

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
