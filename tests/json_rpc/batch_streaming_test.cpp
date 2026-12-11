#define BOOST_TEST_MODULE json_rpc_batch_streaming
#include <boost/test/unit_test.hpp>

#include <graphene/plugins/json_rpc/plugin.hpp>
#include <graphene/plugins/json_rpc/utility.hpp>

#include <fc/io/json.hpp>

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

// Runs the real json_rpc::plugin::call() against stub methods. The contract under test:
// a method that answers more than once (a subscription) is refused inside a batch before
// it runs; on its own it keeps delivering, and a failed delivery reaches the subscriber,
// which is how database_api retires a subscription whose connection has gone.

using namespace graphene::plugins::json_rpc;

namespace {
struct fixture {
    plugin rpc;
    int subscribe_calls = 0;
    std::vector<std::shared_ptr<msg_pack>> subscribers;

    fixture() {
        rpc.plugin_initialize({});
        rpc.add_api_method("database_api", "get_dynamic_global_properties",
                           [](msg_pack &) { return fc::variant("dgp"); });
        rpc.add_api_method("database_api", "set_block_applied_callback", [this](msg_pack &args) {
            ++subscribe_calls;
            msg_pack_transfer transfer(args);
            subscribers.push_back(transfer.msg());
            transfer.complete();
            return fc::variant();
        });
    }

    static std::string call(const char *method, int id) {
        return std::string(R"({"jsonrpc":"2.0","id":)") + std::to_string(id) +
               R"(,"method":"call","params":["database_api",")" + method + R"(",[]]})";
    }
};
}  // namespace

BOOST_FIXTURE_TEST_CASE(a_subscription_in_a_batch_is_refused_before_it_registers, fixture) {
    std::vector<std::string> replies;
    rpc.call("[" + call("get_dynamic_global_properties", 1) + "," + call("set_block_applied_callback", 2) +
             "," + call("get_dynamic_global_properties", 3) + "]",
             [&](const std::string &r) { replies.push_back(r); });

    BOOST_CHECK_EQUAL(subscribe_calls, 0);
    BOOST_CHECK(subscribers.empty());
    BOOST_REQUIRE_EQUAL(replies.size(), 1u);

    auto batch = fc::json::from_string(replies[0]).get_array();
    BOOST_REQUIRE_EQUAL(batch.size(), 3u);
    BOOST_CHECK_EQUAL(batch[0]["result"].as_string(), "dgp");
    BOOST_CHECK(!batch[1].get_object().contains("result"));
    BOOST_CHECK_EQUAL(batch[1]["error"]["code"].as_int64(), JSON_RPC_INVALID_REQUEST);
    BOOST_CHECK_EQUAL(batch[1]["id"].as_int64(), 2);
    BOOST_CHECK_EQUAL(batch[2]["result"].as_string(), "dgp");
}

BOOST_FIXTURE_TEST_CASE(a_subscription_on_its_own_delivers_every_answer, fixture) {
    std::vector<std::string> replies;
    rpc.call(call("set_block_applied_callback", 7), [&](const std::string &r) { replies.push_back(r); });

    BOOST_CHECK_EQUAL(subscribe_calls, 1);
    BOOST_REQUIRE_EQUAL(subscribers.size(), 1u);
    BOOST_CHECK(replies.empty());   // no answer until the first block

    subscribers[0]->unsafe_result(fc::variant("block 1"));
    subscribers[0]->unsafe_result(fc::variant("block 2"));
    BOOST_REQUIRE_EQUAL(replies.size(), 2u);
    BOOST_CHECK_EQUAL(fc::json::from_string(replies[0])["result"].as_string(), "block 1");
    BOOST_CHECK_EQUAL(fc::json::from_string(replies[1])["result"].as_string(), "block 2");
    BOOST_CHECK_EQUAL(fc::json::from_string(replies[1])["id"].as_int64(), 7);
}

BOOST_FIXTURE_TEST_CASE(a_failed_delivery_reaches_the_subscriber_for_cleanup, fixture) {
    bool connected = true;
    int delivered = 0;
    rpc.call(call("set_block_applied_callback", 9), [&](const std::string &) {
        if (!connected) throw std::runtime_error("connection closed");
        ++delivered;
    });
    BOOST_REQUIRE_EQUAL(subscribers.size(), 1u);

    subscribers[0]->unsafe_result(fc::variant("block 1"));
    connected = false;
    // database_api catches this and retires the subscription; swallowing it would leak it.
    BOOST_CHECK_THROW(subscribers[0]->unsafe_result(fc::variant("block 2")), std::runtime_error);
    BOOST_CHECK_EQUAL(delivered, 1);
}
