#define BOOST_TEST_MODULE webserver_forwarded_for
#include <boost/test/unit_test.hpp>
#include <graphene/plugins/webserver/forwarded_for.hpp>

#include <set>

namespace {
    const std::set<std::string> proxies{"10.0.0.1", "10.0.0.2"};

    /// Stand-in for the plugin's normalize_ip + valid_ip_text: digits and dots only.
    std::string normalize(const std::string &hop) {
        return !hop.empty() && hop.find_first_not_of("0123456789.") == std::string::npos ? hop : "";
    }
    std::string client(const std::string &peer, const std::string &header) {
        return graphene::plugins::webserver::detail::forwarded_client_ip(peer, header, proxies, normalize);
    }
}

BOOST_AUTO_TEST_CASE(a_direct_peer_is_itself_whatever_it_claims) {
    BOOST_CHECK_EQUAL(client("203.0.113.9", "1.2.3.4"), "203.0.113.9");
}

BOOST_AUTO_TEST_CASE(the_hop_our_proxy_appended_is_the_client) {
    BOOST_CHECK_EQUAL(client("10.0.0.1", "198.51.100.7"), "198.51.100.7");
    BOOST_CHECK_EQUAL(client("10.0.0.1", " 198.51.100.7 , 10.0.0.2"), "198.51.100.7");
}

BOOST_AUTO_TEST_CASE(what_the_client_wrote_itself_is_not_believed) {
    BOOST_CHECK_EQUAL(client("10.0.0.1", "1.2.3.4, 198.51.100.7"), "198.51.100.7");
}

// The bypass: one bogus hop used to make the lookup answer with the proxy's address.
BOOST_AUTO_TEST_CASE(a_malformed_hop_does_not_hide_the_client) {
    BOOST_CHECK_EQUAL(client("10.0.0.1", "z, 198.51.100.7"), "198.51.100.7");
    BOOST_CHECK_EQUAL(client("10.0.0.1", ", 198.51.100.7"), "198.51.100.7");
    BOOST_CHECK_EQUAL(client("10.0.0.1", "z, 198.51.100.7, 10.0.0.2"), "198.51.100.7");
}

BOOST_AUTO_TEST_CASE(an_oversized_header_does_not_hide_the_client) {
    const std::string padding(5000, '1');
    BOOST_CHECK_EQUAL(client("10.0.0.1", padding + ", 198.51.100.7"), "198.51.100.7");
    // The hop the cut goes through is dropped, not read as a shorter address: the last
    // 4096 bytes here start with ".100.7".
    std::string chain = "198.51.100.7";
    for (int i = 0; i < 409; ++i) chain += ", 10.0.0.2";
    BOOST_REQUIRE_EQUAL(chain.size(), 4096u + 6u);
    BOOST_CHECK_EQUAL(client("10.0.0.1", chain), "10.0.0.2");
}

BOOST_AUTO_TEST_CASE(without_a_usable_hop_the_proxy_stands_for_the_client) {
    BOOST_CHECK_EQUAL(client("10.0.0.1", ""), "10.0.0.1");
    BOOST_CHECK_EQUAL(client("10.0.0.1", "198.51.100.7, z"), "10.0.0.1");
}
