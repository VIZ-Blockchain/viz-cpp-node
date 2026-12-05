// On1x's review of #307: trx.id() does not cover the signatures, so "the node knows this ID"
// cannot stand in for "the node holds the signed transaction in this request".
#define BOOST_TEST_MODULE network_broadcast_same_signed_transaction
#include <boost/test/unit_test.hpp>
#include <graphene/plugins/network_broadcast_api/accept_and_relay.hpp>
#include <graphene/plugins/network_broadcast_api/same_signed_transaction.hpp>

#include <fc/io/raw.hpp>

#include <stdexcept>

using graphene::plugins::network_broadcast_api::accept_and_relay;
using graphene::plugins::network_broadcast_api::same_signed_transaction;
using graphene::protocol::signed_transaction;
using graphene::protocol::signature_type;

namespace {
    signed_transaction make_trx(unsigned char sig_byte) {
        signed_transaction trx;
        trx.ref_block_num = 7;
        trx.ref_block_prefix = 42;
        trx.expiration = fc::time_point_sec(1700000000);
        signature_type sig;
        for (auto &b : sig.data) {
            b = sig_byte;
        }
        trx.signatures.push_back(sig);
        return trx;
    }

    struct outcome { bool threw; bool relayed; };

    // The node stored `held` (as packed_trx); a request for `requested` is rejected by accept.
    outcome rejected_request(const signed_transaction &held, const signed_transaction &requested) {
        const std::vector<char> stored = fc::raw::pack(held);
        outcome o{false, false};
        try {
            accept_and_relay(
                [&] { throw std::runtime_error("Duplicate transaction check failed"); },
                [&] { return held.id() == requested.id() && same_signed_transaction(stored, requested); },
                [&] { o.relayed = true; });
        } catch (const std::runtime_error &) {
            o.threw = true;
        }
        return o;
    }
}

BOOST_AUTO_TEST_CASE(exact_duplicate_still_relays) {
    const auto trx = make_trx(1);
    const auto o = rejected_request(trx, trx);
    BOOST_CHECK(!o.threw && o.relayed);
}

BOOST_AUTO_TEST_CASE(matching_id_with_other_signatures_is_rejected_and_not_relayed) {
    const auto held = make_trx(1);
    const auto requested = make_trx(2);
    BOOST_REQUIRE(held.id() == requested.id());   // the premise: signatures are not in the ID
    const auto o = rejected_request(held, requested);
    BOOST_CHECK(o.threw && !o.relayed);
}

BOOST_AUTO_TEST_CASE(matching_id_with_an_extra_signature_is_rejected_and_not_relayed) {
    const auto held = make_trx(1);
    auto requested = held;
    requested.signatures.push_back(make_trx(3).signatures.front());
    BOOST_REQUIRE(held.id() == requested.id());
    const auto o = rejected_request(held, requested);
    BOOST_CHECK(o.threw && !o.relayed);
}
