#pragma once

#include <boost/multi_index_container.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index/ordered_index.hpp>

#include <cstdint>
#include <utility>

namespace graphene { namespace plugins { namespace network_broadcast_api {

    /**
     * Callbacks of the requests that wait for their transaction to reach a block or expire.
     *
     * Several requests may wait for the same transaction ID (the ID does not cover the
     * signatures), so each add() is its own registration: it never replaces another one, and
     * remove() drops only the registration it is given. Not thread safe, the owner locks.
     */
    template<typename Id, typename Time, typename Callback>
    class confirmation_callbacks {
    public:
        using registration = uint64_t;

        registration add(const Id &id, const Time &expiration, Callback callback) {
            _entries.insert(entry{++_last, id, expiration, std::move(callback)});
            return _last;
        }

        /// No-op when the registration has already been confirmed or expired.
        void remove(registration r) {
            _entries.erase(r);
        }

        bool empty() const {
            return _entries.empty();
        }

        /// Calls f(callback) for every registration of this ID and drops them.
        template<typename F>
        void confirm(const Id &id, F &&f) {
            auto &idx = _entries.template get<by_id>();
            const auto range = idx.equal_range(id);
            for (auto itr = range.first; itr != range.second; ++itr) {
                f(itr->callback);
            }
            idx.erase(range.first, range.second);
        }

        /// Calls f(id, callback) for every registration that expires before `now` and drops them.
        template<typename F>
        void expire(const Time &now, F &&f) {
            auto &idx = _entries.template get<by_expiration>();
            const auto end = idx.lower_bound(now);
            for (auto itr = idx.begin(); itr != end; ++itr) {
                f(itr->id, itr->callback);
            }
            idx.erase(idx.begin(), end);
        }

    private:
        struct entry {
            registration seq;
            Id id;
            Time expiration;
            Callback callback;
        };
        struct by_id;
        struct by_expiration;

        boost::multi_index_container<
            entry,
            boost::multi_index::indexed_by<
                boost::multi_index::ordered_unique<
                    boost::multi_index::member<entry, registration, &entry::seq> >,
                boost::multi_index::ordered_non_unique<
                    boost::multi_index::tag<by_id>,
                    boost::multi_index::member<entry, Id, &entry::id> >,
                boost::multi_index::ordered_non_unique<
                    boost::multi_index::tag<by_expiration>,
                    boost::multi_index::member<entry, Time, &entry::expiration> >
            >
        > _entries;
        registration _last = 0;
    };

} } } // graphene::plugins::network_broadcast_api
