#include <boost/test/unit_test.hpp>
#include <graphene/plugins/prediction_market_api/meta_backfill.hpp>

#include <string>
#include <vector>

using namespace graphene::plugins::prediction_market_api;

namespace {
struct market {
    struct { int64_t _id; } id;
    struct timestamp {
        uint32_t value;
        uint32_t sec_since_epoch() const { return value; }
        bool operator==(timestamp other) const { return value == other.value; }
    } created_time;
    bool missing;
};

std::map<uint32_t, market_id_span> spans(const std::vector<market>& rows, int64_t next) {
    return missing_market_spans(rows.begin(), rows.end(), next, [](const market& m) { return m.missing; });
}

using assignments = std::vector<std::pair<int64_t, int>>;
assignments recover(market_id_span span, const std::vector<int>& operations) {
    assignments result;
    span.visit_creates(operations, [&](int64_t id, int op) { result.emplace_back(id, op); });
    return result;
}
}

BOOST_AUTO_TEST_CASE(meta_backfill_keeps_the_creation_time_and_order) {
    // Old markets can have identical terms. The only create at time 20 belongs to ID 3,
    // even when that market already has its metadata and the older one is missing it.
    auto index = spans({{{0},{10},true}, {{1},{14},false}, {{2},{18},false}, {{3},{20},false}}, 4);
    BOOST_CHECK(index.count(20) == 0);
    BOOST_CHECK(index.count(19) == 0);
    BOOST_REQUIRE(index.count(10) == 1);
    BOOST_CHECK(recover(index.at(10), {70}) == (assignments{{0,70}}));

    index = spans({{{0},{10},true}, {{1},{14},false}, {{2},{18},false}, {{3},{20},true}}, 4);
    BOOST_CHECK(recover(index.at(20), {71}) == (assignments{{3,71}}));
}

BOOST_AUTO_TEST_CASE(meta_backfill_counts_present_metadata_and_removed_ids) {
    // IDs 4 and 6 survive, 5 was removed. Operations stay at their original ordinal.
    auto index = spans({{{3},{10},false}, {{4},{11},false}, {{6},{11},true}, {{7},{13},false}}, 8);
    BOOST_CHECK(recover(index.at(11), {20,21,22}) == (assignments{{4,20},{5,21},{6,22}}));
    BOOST_CHECK(recover(index.at(11), {20,22}).empty());
    BOOST_CHECK(recover(index.at(11), {20,21,22,23}).empty());
}

BOOST_AUTO_TEST_CASE(meta_backfill_leaves_unproven_edges_empty) {
    // A deleted neighbour or an indirect create widens the bounds beyond the direct creates.
    auto index = spans({{{2},{11},true}, {{3},{12},false}, {{5},{13},true}}, 8);
    BOOST_CHECK(recover(index.at(11), {1}).empty());
    BOOST_CHECK(recover(index.at(13), {2}).empty());
    BOOST_CHECK(spans({}, 0).empty());
}

BOOST_AUTO_TEST_CASE(meta_backfill_requires_each_ordered_outcome) {
    struct outcome { int market; unsigned outcome_index; std::string label; };
    const std::vector<std::string> labels{"One","Two"};
    const std::vector<outcome> rows{{10,0,"One"},{10,1,"Two"},{11,0,"One"}};
    BOOST_CHECK(backfill_outcomes_match(10, labels, rows.begin(), rows.end()));
    BOOST_CHECK(!backfill_outcomes_match(10, labels, rows.begin(), rows.begin()+1));
    BOOST_CHECK(!backfill_outcomes_match(10, labels, rows.begin()+1, rows.end()));
    BOOST_CHECK(!backfill_outcomes_match(10, labels, rows.begin()+2, rows.end()));
    const std::vector<std::string> reversed{"Two","One"}, prefix{"One","T"};
    BOOST_CHECK(!backfill_outcomes_match(10, reversed, rows.begin(), rows.end()));
    BOOST_CHECK(!backfill_outcomes_match(10, prefix, rows.begin(), rows.end()));
}

BOOST_AUTO_TEST_CASE(meta_backfill_recovers_metadata_after_result_announcement) {
    struct market_record {
        unsigned created_time, market_type, outcome_count, betting_expiration, result_expiration;
        std::string creator, url;
    };
    struct create_record {
        unsigned market_type, betting_expiration, result_expiration;
        std::string creator, url;
        std::vector<std::string> outcomes;
    };
    market_record m{10, 0, 2, 20, 25, "creator", "market"};
    create_record op{0, 20, 30, "creator", "market", {"A","B"}};
    BOOST_CHECK(backfill_market_matches(m, op, 10u));
    BOOST_CHECK(!backfill_market_matches(m, op, 11u));
    op.url = "mark";
    BOOST_CHECK(!backfill_market_matches(m, op, 10u));
}
