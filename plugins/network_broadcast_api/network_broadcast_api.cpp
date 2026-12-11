#include <graphene/plugins/network_broadcast_api/network_broadcast_api_plugin.hpp>
#include <graphene/plugins/network_broadcast_api/accept_and_relay.hpp>
#include <graphene/plugins/network_broadcast_api/confirmation_callbacks.hpp>
#include <graphene/plugins/network_broadcast_api/same_signed_transaction.hpp>
#include <graphene/chain/chain_objects.hpp>      // transaction_object.hpp needs its `bip` alias
#include <graphene/chain/transaction_object.hpp>
#include <graphene/plugins/json_rpc/utility.hpp>

#include <appbase/application.hpp>

#include <boost/thread/future.hpp>
#include <boost/thread/lock_guard.hpp>

namespace graphene {
    namespace plugins {
        namespace network_broadcast_api {


            using std::vector;
            using fc::variant;
            using fc::optional;


            struct network_broadcast_api_plugin::impl final {
            public:
                impl() : _p2p(appbase::app().get_plugin<p2p::p2p_plugin>()),
                         _chain(appbase::app().get_plugin<chain::plugin>()),
                         _json_rpc(appbase::app().get_plugin<json_rpc::plugin>()) {
                }

                void accept_and_relay(const signed_transaction &trx) {
                    network_broadcast_api::accept_and_relay(
                        [&] { _chain.accept_transaction(trx); },
                        [&] {
                            // The ID alone is not enough: it does not cover the signatures, so
                            // a request with the same body and other signatures would pass.
                            auto &db = _chain.db();
                            return db.with_weak_read_lock([&] {
                                const auto &idx = db.get_index<graphene::chain::transaction_index>()
                                                      .indices().get<graphene::chain::by_trx_id>();
                                const auto itr = idx.find(trx.id());
                                return itr != idx.end() && same_signed_transaction(itr->packed_trx, trx);
                            });
                        },
                        [&] { _p2p.broadcast_transaction(trx); });
                }

                // For the variants that answer when the transaction reaches a block or expires.
                // The callback is registered before the push, so a block cannot slip in between,
                // but it is not answered until the push has accepted this very request: a block
                // may carry the same ID while the push is still running or about to fail.
                // A rejected request is answered with its rejection only, so drop its
                // registration before rethrowing: its own one, another request may wait for the
                // same ID.
                template<typename Msg>
                void accept_and_relay_with_confirmation(const signed_transaction &trx, Msg msg) {
                    callbacks::registration registration;
                    {
                        boost::lock_guard<boost::mutex> guard(_mtx);
                        registration = _callbacks.add(trx.id(), trx.expiration,
                            [msg](const broadcast_transaction_synchronous_t &r) {
                                if (msg->valid()) {
                                    msg->result(r);
                                }
                            });
                    }
                    try {
                        accept_and_relay(trx);
                    } catch (...) {
                        boost::lock_guard<boost::mutex> guard(_mtx);
                        _callbacks.remove(registration);
                        throw;
                    }
                    callbacks::answers answers;
                    {
                        boost::lock_guard<boost::mutex> guard(_mtx);
                        _callbacks.accept(registration, answers);
                    }
                    run(answers);
                }

                /// Called with _mtx released: an answer may start the next request of a batch
                /// right here, and that request locks _mtx.
                static void run(const std::vector<std::function<void()>> &answers) {
                    callbacks::run(answers, [] {
                        try {
                            throw;
                        } catch (const fc::exception &e) {
                            elog("confirmation answer failed: ${e}", ("e", e.to_detail_string()));
                        } catch (const std::exception &e) {
                            elog("confirmation answer failed: ${e}", ("e", e.what()));
                        } catch (...) {
                            elog("confirmation answer failed");
                        }
                    });
                }

                using callbacks = confirmation_callbacks<transaction_id_type, time_point_sec, broadcast_transaction_synchronous_t>;

                p2p::p2p_plugin &_p2p;
                chain::plugin &_chain;
                json_rpc::plugin &_json_rpc;
                callbacks _callbacks;
                boost::mutex _mtx;
            };

            network_broadcast_api_plugin::network_broadcast_api_plugin() {

            }

            network_broadcast_api_plugin::~network_broadcast_api_plugin() {
            }

            DEFINE_API(network_broadcast_api_plugin, broadcast_transaction) {
                auto n_args = args.args->size();
                FC_ASSERT(n_args >= 1, "Expected at least 1 argument, got 0");
                auto trx = args.args->at(0).as<signed_transaction>();
                if (n_args > 1) {
                    const auto max_block_age = args.args->at(1).as<uint32_t>();
                    FC_ASSERT(!check_max_block_age(max_block_age));
                }

                pimpl->accept_and_relay(trx);

                return broadcast_transaction_return();
            }

            DEFINE_API(network_broadcast_api_plugin, broadcast_transaction_synchronous) {
                const auto n_args = args.args->size();
                FC_ASSERT(n_args >= 1, "Expected at least 1 argument, got 0");
                auto trx = args.args->at(0).as<signed_transaction>();
                if (n_args > 1) {
                    const auto max_block_age = args.args->at(1).as<uint32_t>();
                    FC_ASSERT(!check_max_block_age(max_block_age));
                }

                // Delegate connection handlers to callback
                msg_pack_transfer transfer(args);
                pimpl->accept_and_relay_with_confirmation(trx, transfer.msg());
                transfer.complete();

                return {};
            }

            DEFINE_API(network_broadcast_api_plugin, broadcast_block) {
                const auto n_args = args.args->size();
                FC_ASSERT(n_args == 1, "Expected 1 argument, got 0");
                auto block = args.args->at(0).as<signed_block>();
                pimpl->_chain.accept_block(block);
                pimpl->_p2p.broadcast_block(block);
                return broadcast_block_return();
            }


            DEFINE_API(network_broadcast_api_plugin,broadcast_transaction_with_callback){
                // TODO: implement commit semantic for delegating connection handlers
                const auto n_args = args.args->size();
                FC_ASSERT(n_args >= 2, "Expected at least 1 argument, got 0");
                auto trx = args.args->at(1).as<signed_transaction>();
                if (n_args > 2) {
                    const auto max_block_age = args.args->at(2).as<uint32_t>();
                    FC_ASSERT(!check_max_block_age(max_block_age));
                }

                trx.validate();

                // Delegate connection handlers to callback
                msg_pack_transfer transfer(args);
                pimpl->accept_and_relay_with_confirmation(trx, transfer.msg());
                transfer.complete();

                return {};

            }

            bool network_broadcast_api_plugin::check_max_block_age(int32_t max_block_age) const {
                return pimpl->_chain.db().with_weak_read_lock([&]() {
                    if (max_block_age < 0) {
                        return false;
                    }

                    fc::time_point_sec now = fc::time_point::now();
                    const auto &dgpo = pimpl->_chain.db().get_dynamic_global_properties();

                    return (dgpo.time < now - fc::seconds(max_block_age));
                });
            }

            void network_broadcast_api_plugin::set_program_options(boost::program_options::options_description &cli, boost::program_options::options_description &cfg) {
            }

            void network_broadcast_api_plugin::plugin_initialize(const boost::program_options::variables_map &options) {
                pimpl.reset(new impl);
                JSON_RPC_REGISTER_API(NETWORK_BROADCAST_API_PLUGIN_NAME);
                on_applied_block_connection = appbase::app().get_plugin<chain::plugin>().db().applied_block.connect(
                    [&](const signed_block &b) {
                        on_applied_block(b);
                    }
                );
            }

            void network_broadcast_api_plugin::plugin_startup() {
            }

            void network_broadcast_api_plugin::plugin_shutdown() {
                on_applied_block_connection.disconnect();
            }

            void network_broadcast_api_plugin::on_applied_block(const signed_block &b) { try {
                    impl::callbacks::answers answers;
                    {
                        boost::lock_guard< boost::mutex > guard( pimpl->_mtx );
                        int32_t block_num = int32_t(b.block_num());
                        if( !pimpl->_callbacks.empty() ) {
                            for( size_t trx_num = 0; trx_num < b.transactions.size(); ++trx_num ) {
                                const auto id = b.transactions[trx_num].id();
                                pimpl->_callbacks.confirm( id, broadcast_transaction_synchronous_t( id, block_num, int32_t( trx_num ), false ), answers );
                            }
                        }

                        /// The confirmed ones are gone by now, the rest of the expired never made it
                        pimpl->_callbacks.expire( b.timestamp, [&]( const transaction_id_type& id ) {
                            return broadcast_transaction_synchronous_t( id, block_num, -1, true );
                        }, answers );
                    }
                    // Not here: applied_block is emitted under the chain read lock, and an answer
                    // may continue a batch whose next request (a broadcast) needs the write lock.
                    if( !answers.empty() ) {
                        pimpl->_json_rpc.post( [answers = std::move( answers )] { impl::run( answers ); } );
                    }
                } FC_LOG_AND_RETHROW() }
        }
    }
} // graphene::plugins::network_broadcast_api
