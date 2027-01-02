#pragma once

#include <boost/signals2/connection.hpp>

#include <functional>
#include <list>
#include <memory>
#include <mutex>

namespace graphene { namespace plugins { namespace database_api {

    /**
     * The set_block_applied_callback subscriptions.
     *
     * Subscriptions are added from the webserver pool, in parallel, and retired from the
     * applied_block thread when a delivery fails (the connection is gone). Both sides use one
     * mutex. A slot never relies on a connection handle published after connect() returns: a
     * block can be delivered before that. Instead signals2 hands each slot its own connection
     * (connect_extended). A slot also keeps its subscription alive and retires it at most once.
     *
     * An owner (the connection a subscription answers to) holds one live subscription at a
     * time: every one of them receives every block until the connection closes, so more than
     * one is only a multiplier on the node's per-block work.
     */
    template<typename Block>
    class block_subscriptions final {
    public:
        using callback_type = std::function<void(const Block &)>;

        ~block_subscriptions() {
            std::lock_guard<std::mutex> guard(_mutex);
            for (auto &sub : _active) {
                sub->connection.disconnect();
            }
        }

        /// @return false, and nothing is registered, if the owner already has a live subscription.
        /// An empty owner is not limited.
        template<typename Signal>
        bool add(Signal &signal, callback_type callback, std::weak_ptr<void> owner = std::weak_ptr<void>()) {
            auto sub = std::make_shared<subscription>();
            sub->callback = std::move(callback);
            sub->owner = owner;
            {
                const auto live_owner = owner.lock();
                std::lock_guard<std::mutex> guard(_mutex);
                if (live_owner) {
                    for (const auto &other : _active) {
                        if (!other->retired && other->owner.lock() == live_owner) {
                            return false;
                        }
                    }
                }
                _active.push_back(sub);
                sub->it = std::prev(_active.end());
            }
            auto connection = signal.connect_extended(
                [this, sub](const boost::signals2::connection &self, const Block &block) {
                    try {
                        sub->callback(block);
                    } catch (...) {
                        self.disconnect();
                        std::lock_guard<std::mutex> guard(_mutex);
                        if (!sub->retired) {
                            sub->retired = true;
                            _retired.push_back(sub);
                        }
                    }
                });
            std::lock_guard<std::mutex> guard(_mutex);
            sub->connection = connection;   // only for the destructor; a slot has its own
            return true;
        }

        /// Forget the subscriptions retired since the last call.
        void clear_retired() {
            std::lock_guard<std::mutex> guard(_mutex);
            for (auto &sub : _retired) {
                _active.erase(sub->it);
            }
            _retired.clear();
        }

        std::size_t active_count() const {
            std::lock_guard<std::mutex> guard(_mutex);
            return _active.size();
        }

    private:
        struct subscription {
            callback_type callback;
            std::weak_ptr<void> owner;
            boost::signals2::connection connection;
            typename std::list<std::shared_ptr<subscription>>::iterator it;
            bool retired = false;   // guarded by _mutex
        };

        mutable std::mutex _mutex;
        std::list<std::shared_ptr<subscription>> _active;
        std::list<std::shared_ptr<subscription>> _retired;
    };

} } } // graphene::plugins::database_api
