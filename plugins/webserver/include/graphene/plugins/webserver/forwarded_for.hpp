#pragma once

#include <string>
#include <vector>

namespace graphene { namespace plugins { namespace webserver { namespace detail {

    /**
     * The client address behind our reverse proxies, from X-Forwarded-For.
     *
     * `peer` is the authenticated TCP peer. Each proxy appends the address it received the
     * request from, so the header is trusted from the right for as long as the hop that
     * wrote it is one of `trusted`; everything further left is the client's own text.
     * `normalize(hop)` returns the canonical form of an address, or an empty string.
     *
     * A malformed hop or an oversized header only ends that walk. It used to make the whole
     * lookup return the proxy's address, so a client that sent one bogus hop got past the
     * blacklist and spent the proxy's rate-limit bucket instead of its own.
     */
    template<typename TrustedSet, typename Normalize>
    std::string forwarded_client_ip(std::string peer, std::string header,
                                    const TrustedSet &trusted, Normalize &&normalize) {
        if (!trusted.count(peer)) return peer;
        if (header.size() > 4096) {
            // Keep the right end and drop the hop the cut went through.
            header.erase(0, header.size() - 4096);
            const auto comma = header.find(',');
            header.erase(0, comma == std::string::npos ? header.size() : comma + 1);
        }
        std::vector<std::string> hops;
        size_t start = 0;
        while (start < header.size()) {
            const size_t end = header.find(',', start);
            std::string hop = header.substr(start, end == std::string::npos ? end : end - start);
            const auto first = hop.find_first_not_of(" \t");
            const auto last = hop.find_last_not_of(" \t");
            hop = first == std::string::npos ? "" : normalize(hop.substr(first, last - first + 1));
            if (hop.empty()) hops.clear();   // nothing to the left of a bad hop is trusted
            else hops.push_back(hop);
            if (end == std::string::npos) break;
            start = end + 1;
        }
        // Walk from the authenticated TCP peer towards the client. Never trust
        // the leftmost address supplied by an untrusted hop.
        for (auto it = hops.rbegin(); it != hops.rend() && trusted.count(peer); ++it)
            peer = *it;
        return peer;
    }

} } } } // graphene::plugins::webserver::detail
