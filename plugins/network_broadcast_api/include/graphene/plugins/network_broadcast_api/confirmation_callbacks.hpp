#pragma once

#include <boost/multi_index_container.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index/ordered_index.hpp>
#include <boost/optional.hpp>

#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

namespace graphene { namespace plugins { namespace network_broadcast_api {

    /**
     * Callbacks of the requests that wait for their transaction to reach a block or expire.
     *
     * Several requests may wait for the same transaction ID (the ID does not cover the
     * signatures), so each add() is its own registration: it never replaces another one, and
     * remove() drops only the registration it is given.
     *
     * A registration is added before the node has accepted its request, so that no block slips
     * in between, but it is answered only after accept(). A confirmation or expiration seen
     * earlier is kept and delivered by accept(); remove() of a rejected request drops it
     * unanswered. Not thread safe, the owner locks.
     *
     * No callback is called from here. accept(), confirm() and expire() append the answers
     * that are due to `out`, and the owner runs them after it has released its lock: an
     * answer may start the next request of a JSON-RPC batch on the same thread, and that
     * request takes the same lock.
     */
    template<typename Id, typename Time, typename Result>
    class confirmation_callbacks {
    public:
        using registration = uint64_t;
        using callback = std::function<void(const Result &)>;
        using answers = std::vector<std::function<void()>>;

        registration add(const Id &id, const Time &expiration, callback cb) {
            _entries.insert(entry{++_last, id, expiration, std::move(cb)});
            return _last;
        }

        /// The request of this registration was accepted: answer it now if its result is
        /// already known, from now on answer it as soon as the result is.
        void accept(registration r, answers &out) {
            const auto itr = _entries.find(r);
            if (itr == _entries.end()) {
                return;
            }
            if (itr->held) {
                out.push_back(answer(*itr, *itr->held));
                _entries.erase(itr);
            } else {
                itr->accepted = true;
            }
        }

        /// The request of this registration was rejected: it is never answered from here.
        void remove(registration r) {
            _entries.erase(r);
        }

        bool empty() const {
            return _entries.empty();
        }

        /// Every registration of this ID gets `result`.
        void confirm(const Id &id, const Result &result, answers &out) {
            auto &idx = _entries.template get<by_id>();
            const auto range = idx.equal_range(id);
            for (auto itr = range.first; itr != range.second;) {
                itr = settle(idx, itr, result, out);
            }
        }

        /// Every registration that expires before `now` gets make_result(id).
        template<typename F>
        void expire(const Time &now, F &&make_result, answers &out) {
            auto &idx = _entries.template get<by_expiration>();
            const auto end = idx.lower_bound(now);
            for (auto itr = idx.begin(); itr != end;) {
                itr = settle(idx, itr, make_result(itr->id), out);
            }
        }

        /// Runs the collected answers, with the owner's lock released. Their registrations are
        /// gone already, so an answer that throws (its connection closed under the send) must
        /// not take the rest with it: on_failure() is called inside the handler, the loop goes on.
        template<typename F>
        static void run(const answers &due, F &&on_failure) {
            for (const auto &answer : due) {
                try {
                    answer();
                } catch (...) {
                    on_failure();
                }
            }
        }

    private:
        struct entry {
            registration seq;
            Id id;
            Time expiration;
            callback cb;
            // Not part of any index key, so they change in place.
            mutable bool accepted = false;
            mutable boost::optional<Result> held;

            entry(registration s, const Id &i, const Time &e, callback c)
                : seq(s), id(i), expiration(e), cb(std::move(c)) {
            }
        };
        struct by_id;
        struct by_expiration;

        static std::function<void()> answer(const entry &e, const Result &result) {
            const auto cb = e.cb;
            return [cb, result] { cb(result); };
        }

        /// Answers and drops an accepted registration, keeps the first result of a pending one.
        template<typename Index, typename Iterator>
        Iterator settle(Index &idx, Iterator itr, const Result &result, answers &out) {
            if (itr->accepted) {
                out.push_back(answer(*itr, result));
                return idx.erase(itr);
            }
            if (!itr->held) {
                itr->held = result;
            }
            return ++itr;
        }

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
