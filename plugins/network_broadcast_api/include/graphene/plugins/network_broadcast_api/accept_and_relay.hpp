#pragma once

namespace graphene { namespace plugins { namespace network_broadcast_api {

    /**
     * Push a transaction into the local chain, then relay it to peers.
     *
     * A rejection is rethrown and nothing is relayed, unless the node already holds this exact
     * signed transaction (pending or in a recent block): that "duplicate" rejection must still relay,
     * or a transaction the node took from another path never reaches its peers (695c5582).
     */
    template<typename Accept, typename IsKnown, typename Relay>
    void accept_and_relay(Accept &&accept, IsKnown &&is_known, Relay &&relay) {
        try {
            accept();
        } catch (...) {
            if (!is_known()) {
                throw;
            }
        }
        relay();
    }

} } } // graphene::plugins::network_broadcast_api
