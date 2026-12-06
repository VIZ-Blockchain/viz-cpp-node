#pragma once

#include <graphene/protocol/transaction.hpp>

#include <fc/io/raw.hpp>

#include <algorithm>
#include <vector>

namespace graphene { namespace plugins { namespace network_broadcast_api {

    /**
     * True when `stored` (a transaction_object's packed_trx) is exactly `trx`, signatures included.
     *
     * trx.id() hashes only the base transaction, so a matching ID does not mean the node holds the
     * signed transaction in this request: the same body with other signatures has the same ID.
     */
    template<typename Bytes>
    bool same_signed_transaction(const Bytes &stored, const protocol::signed_transaction &trx) {
        const std::vector<char> wire = fc::raw::pack(trx);
        return stored.size() == wire.size() && std::equal(wire.begin(), wire.end(), stored.begin());
    }

} } } // graphene::plugins::network_broadcast_api
