#include <graphene/plugins/database_api/plugin.hpp>
#include <graphene/chain/agent_evaluator.hpp>
#include <graphene/protocol/sign_state.hpp>
#include <graphene/chain/agent_objects.hpp>
#include <graphene/protocol/operation_util_impl.hpp>


#include <graphene/protocol/get_config.hpp>

#include <fc/bloom_filter.hpp>
#include <fc/smart_ref_impl.hpp>

#include <boost/range/iterator_range.hpp>
#include <boost/algorithm/string.hpp>
#include <memory>
#include <mutex>
#include <graphene/plugins/json_rpc/plugin.hpp>

#define GET_REQUIRED_FEES_MAX_RECURSION 4

#define CHECK_ARG_SIZE(s) \
   FC_ASSERT( args.args->size() == s, "Expected #s argument(s), was ${n}", ("n", args.args->size()) );
#define CHECK_ARGS_COUNT(min, max) \
   FC_ASSERT(n_args >= min && n_args <= max, "Expected #min-#max arguments, got ${n}", ("n", n_args));


namespace graphene { namespace plugins { namespace database_api {

using protocol::share_type;

// Case-sensitive "does this account's name start with prefix" test for the marketplace
// listings. Names on chain are already lowercase, so no folding is needed here.
static bool name_has_prefix(const account_object &acc, const std::string &prefix) {
    const std::string name = acc.name;
    return name.size() >= prefix.size() && 0 == name.compare(0, prefix.size(), prefix);
}

// The marketplace listings filter by name prefix by walking the existing by_name index over the
// prefix range (lower_bound seek + stop once the name no longer matches). Walking accounts rather
// than a dedicated (on_sale, name) index keeps us from adding anything to account_index: a new
// index grows the multi_index node and chainbase::validate() then refuses to open shared memory
// written by an older binary, which would force a snapshot reload on every node. The cap bounds
// the walk for pathologically short prefixes; hitting it logs and returns a partial page.
static constexpr uint32_t MAX_MARKET_PREFIX_SCAN = 100000;

struct block_applied_callback_info {
    using ptr = std::shared_ptr<block_applied_callback_info>;
    using cont = std::list<ptr>;

    block_applied_callback callback;
    boost::signals2::connection connection;
    cont::iterator it;

    void connect(
        boost::signals2::signal<void(const signed_block &), graphene::chain::applied_block_timing_combiner> &sig,
        cont &free_cont,
        std::mutex &mutex,
        block_applied_callback cb
    ) {
        callback = cb;

        connection = sig.connect([this, &free_cont, &mutex](const signed_block &block) {
            try {
                this->callback(fc::variant(block));
            } catch (...) {
                std::lock_guard<std::mutex> guard(mutex);
                free_cont.push_back(*this->it);
                this->connection.disconnect();
            }
        });
    }
};


struct plugin::api_impl final {
public:
    api_impl();
    ~api_impl();

    void startup() {
    }

    // Subscriptions
    void set_subscribe_callback(std::function<void(const variant &)> cb, bool clear_filter);
    void set_pending_transaction_callback(std::function<void(const variant &)> cb);
    void set_block_applied_callback(block_applied_callback cb);
    void clear_block_applied_callback();
    void cancel_all_subscriptions();

    // Blocks and transactions
    optional<block_header> get_block_header(uint32_t block_num) const;
    optional<signed_block> get_block(uint32_t block_num) const;
    optional<block_header> get_irreversible_block_header(uint32_t block_num) const;
    optional<signed_block> get_irreversible_block(uint32_t block_num) const;

    // Accounts or subaccounts on sale
    std::vector<account_on_sale_api_object> get_accounts_on_sale(uint32_t from, uint32_t limit) const;
    std::vector<account_on_sale_api_object> get_accounts_on_auction(uint32_t from, uint32_t limit) const;
    std::vector<subaccount_on_sale_api_object> get_subaccounts_on_sale(uint32_t from, uint32_t limit) const;

    // Globals
    fc::variant_object get_config() const;
    dynamic_global_property_api_object get_dynamic_global_properties() const;

    // Accounts
    std::vector<account_api_object> get_accounts(std::vector<std::string> names) const;
    std::vector<optional<account_api_object>> lookup_account_names(const std::vector<std::string> &account_names) const;
    std::set<std::string> lookup_accounts(const std::string &lower_bound_name, uint32_t limit) const;
    uint64_t get_account_count() const;

    // Authority / validation
    std::string get_transaction_hex(const signed_transaction &trx) const;
    std::set<public_key_type> get_required_signatures(const signed_transaction &trx, const flat_set<public_key_type> &available_keys) const;
    std::set<public_key_type> get_potential_signatures(const signed_transaction &trx) const;
    bool verify_authority(const signed_transaction &trx) const;
    bool verify_account_authority(const std::string &name_or_id, const flat_set<public_key_type> &signers) const;

    std::vector<withdraw_route> get_withdraw_routes(std::string account, withdraw_route_type type) const;
    std::vector<proposal_api_object> get_proposed_transactions(const std::string&, uint32_t, uint32_t) const;

    template<typename T>
    void subscribe_to_item(const T &i) const {
        auto vec = fc::raw::pack(i);
        if (!_subscribe_callback) {
            return;
        }

        if (!is_subscribed_to_item(i)) {
            idump((i));
            _subscribe_filter.insert(vec.data(), vec.size());
        }
    }

    template<typename T>
    bool is_subscribed_to_item(const T &i) const {
        if (!_subscribe_callback) {
            return false;
        }

        return _subscribe_filter.contains(i);
    }

    mutable fc::bloom_filter _subscribe_filter;
    std::function<void(const fc::variant &)> _subscribe_callback;
    std::function<void(const fc::variant &)> _pending_trx_callback;


    graphene::chain::database &database() const {
        return _db;
    }

    // Subscriptions arrive from the webserver pool (under a shared read lock, so in
    // parallel); the applied_block thread retires them.
    std::mutex block_applied_callback_mutex;
    block_applied_callback_info::cont active_block_applied_callback;
    block_applied_callback_info::cont free_block_applied_callback;

    boost::signals2::connection _applied_block_conn;

private:

    graphene::chain::database &_db;
};


//void find_accounts(std::set<std::string> &accounts, const discussion &d) {
//    accounts.insert(d.author);
//}

//////////////////////////////////////////////////////////////////////
//                                                                  //
// Subscriptions                                                    //
//                                                                  //
//////////////////////////////////////////////////////////////////////

void plugin::set_subscribe_callback(std::function<void(const variant &)> cb, bool clear_filter) {
    my->database().with_weak_read_lock([&]() {
        my->set_subscribe_callback(cb, clear_filter);
    });
}

void plugin::api_impl::set_subscribe_callback(
    std::function<void(const variant &)> cb,
    bool clear_filter
) {
    _subscribe_callback = cb;
    if (clear_filter || !cb) {
        static fc::bloom_parameters param;
        param.projected_element_count = 10000;
        param.false_positive_probability = 1.0 / 10000;
        param.maximum_size = 1024 * 8 * 8 * 2;
        param.compute_optimal_parameters();
        _subscribe_filter = fc::bloom_filter(param);
    }
}

void plugin::set_pending_transaction_callback(std::function<void(const variant &)> cb) {
    my->database().with_weak_read_lock([&]() {
        my->set_pending_transaction_callback(cb);
    });
}

void plugin::api_impl::set_pending_transaction_callback(std::function<void(const variant &)> cb) {
    _pending_trx_callback = cb;
}

void plugin::cancel_all_subscriptions() {
    my->database().with_weak_read_lock([&]() {
        my->cancel_all_subscriptions();
    });
}

void plugin::api_impl::cancel_all_subscriptions() {
    set_subscribe_callback(std::function<void(const fc::variant &)>(), true);
}

//////////////////////////////////////////////////////////////////////
//                                                                  //
// Constructors                                                     //
//                                                                  //
//////////////////////////////////////////////////////////////////////

plugin::plugin()  {
}

plugin::~plugin() {
}

plugin::api_impl::api_impl() : _db(appbase::app().get_plugin<chain::plugin>().db())
{
    wlog("creating database plugin ${x}", ("x", int64_t(this)));
}

plugin::api_impl::~api_impl() {
    elog("freeing database plugin ${x}", ("x", int64_t(this)));
}

//////////////////////////////////////////////////////////////////////
//                                                                  //
// Blocks and transactions                                          //
//                                                                  //
//////////////////////////////////////////////////////////////////////

DEFINE_API(plugin, get_block_header) {
    CHECK_ARG_SIZE(1)
    return my->database().with_weak_read_lock([&]() {
        return my->get_block_header(args.args->at(0).as<uint32_t>());
    });
}

optional<block_header> plugin::api_impl::get_block_header(uint32_t block_num) const {
    /* Header-only lookup. This used to go through fetch_block_by_number(), which unpacks
       the whole signed_block and returns its base as the header; the transactions that
       were parsed and dropped cost ~129 KB of heap per unique block, and a client that
       enumerates blocks turns that into gigabytes of RSS on a public node. Measured 19.11.2026: 245-249 MiB per 2000 fresh
       blocks, identical with thread pool 8 and 256 and with prediction_market_api off. */
    auto result = database().fetch_block_header_by_number(block_num);
    if (result) {
        return *result;
    }
    return {};
}

DEFINE_API(plugin, get_irreversible_block_header) {
    CHECK_ARG_SIZE(1)
    return my->database().with_weak_read_lock([&]() {
        return my->get_irreversible_block_header(args.args->at(0).as<uint32_t>());
    });
}

optional<block_header> plugin::api_impl::get_irreversible_block_header(uint32_t block_num) const {
    auto result = database().fetch_block_by_number(block_num);
    if (result) {
        const auto &dgpo = database().get_dynamic_global_properties();
        if(block_num <= dgpo.last_irreversible_block_num){
            return *result;
        }
    }
    return {};
}

DEFINE_API(plugin, get_block) {
    CHECK_ARG_SIZE(1)
    return my->database().with_weak_read_lock([&]() {
        return my->get_block(args.args->at(0).as<uint32_t>());
    });
}

optional<signed_block> plugin::api_impl::get_block(uint32_t block_num) const {
    return database().fetch_block_by_number(block_num);
}

DEFINE_API(plugin, get_irreversible_block) {
    CHECK_ARG_SIZE(1)
    return my->database().with_weak_read_lock([&]() {
        return my->get_irreversible_block(args.args->at(0).as<uint32_t>());
    });
}

optional<signed_block> plugin::api_impl::get_irreversible_block(uint32_t block_num) const {
    auto result = database().fetch_block_by_number(block_num);
    if (result) {
        const auto &dgpo = database().get_dynamic_global_properties();
        if(block_num <= dgpo.last_irreversible_block_num){
            return *result;
        }
    }
    return {};
}

DEFINE_API(plugin, set_block_applied_callback) {
    CHECK_ARG_SIZE(1)

    // Delegate connection handlers to callback
    msg_pack_transfer transfer(args);

    my->database().with_weak_read_lock([&]{
        my->set_block_applied_callback([msg = transfer.msg()](const fc::variant & block_header) {
            msg->unsafe_result(fc::variant(block_header));
        });
    });

    transfer.complete();

    return {};
}

void plugin::api_impl::set_block_applied_callback(std::function<void(const variant &block_header)> callback) {
    auto info_ptr = std::make_shared<block_applied_callback_info>();

    {
        std::lock_guard<std::mutex> guard(block_applied_callback_mutex);
        active_block_applied_callback.push_back(info_ptr);
        info_ptr->it = std::prev(active_block_applied_callback.end());
    }

    info_ptr->connect(database().applied_block, free_block_applied_callback,
                      block_applied_callback_mutex, callback);
}

void plugin::api_impl::clear_block_applied_callback() {
    std::lock_guard<std::mutex> guard(block_applied_callback_mutex);
    for (auto &info: free_block_applied_callback) {
        active_block_applied_callback.erase(info->it);
    }
    free_block_applied_callback.clear();
}

void plugin::clear_block_applied_callback() {
    my->clear_block_applied_callback();
}

//////////////////////////////////////////////////////////////////////
//                                                                  //
// Globals                                                          //
//                                                                  //
//////////////////////////////////////////////////////////////////////

DEFINE_API(plugin, get_config) {
    return my->database().with_weak_read_lock([&]() {
        return my->get_config();
    });
}

fc::variant_object plugin::api_impl::get_config() const {
    // HF16 (#6737): the slot length is chain state, not a compile constant; clients that
    // derive times from block counts must see the live value.
    return database().with_weak_read_lock([&]() {
        return graphene::protocol::get_config(database().block_interval());
    });
}

DEFINE_API(plugin, get_dynamic_global_properties) {
    return my->database().with_weak_read_lock([&]() {
        return my->get_dynamic_global_properties();
    });
}

DEFINE_API(plugin, get_chain_properties) {
    return my->database().with_weak_read_lock([&]() {
        return chain_api_properties(my->database().get_validator_schedule_object().median_props, my->database());
    });
}

dynamic_global_property_api_object plugin::api_impl::get_dynamic_global_properties() const {
    dynamic_global_property_api_object result(
        database().get(dynamic_global_property_object::id_type()));
    // Lowest block this node can serve full data for (history below it is
    // pruned after snapshot import / rolling DLT log).  Lets clients start
    // parsing from here instead of requesting an unavailable gap.
    result.earliest_available_block_num = database().earliest_available_block_num();
    return result;
}

DEFINE_API(plugin, get_hardfork_version) {
    return my->database().with_weak_read_lock([&]() {
        return my->database().get(hardfork_property_object::id_type()).current_hardfork_version;
    });
}

DEFINE_API(plugin, get_next_scheduled_hardfork) {
    return my->database().with_weak_read_lock([&]() {
        scheduled_hardfork shf;
        const auto &hpo = my->database().get(hardfork_property_object::id_type());
        shf.hf_version = hpo.next_hardfork;
        shf.live_time = hpo.next_hardfork_time;
        return shf;
    });
}

//////////////////////////////////////////////////////////////////////
//                                                                  //
// Accounts                                                         //
//                                                                  //
//////////////////////////////////////////////////////////////////////

DEFINE_API(plugin, get_accounts) {
    CHECK_ARG_SIZE(1)
    return my->database().with_weak_read_lock([&]() {
        return my->get_accounts(args.args->at(0).as<vector<std::string> >());
    });
}

std::vector<account_api_object> plugin::api_impl::get_accounts(std::vector<std::string> names) const {
    const auto &idx = _db.get_index<account_index>().indices().get<by_name>();
    const auto &vidx = _db.get_index<validator_vote_index>().indices().get<by_account_validator>();
    std::vector<account_api_object> results;

    for (auto name: names) {
        auto itr = idx.find(name);
        if (itr != idx.end()) {
            results.push_back(account_api_object(*itr, _db));
            auto vitr = vidx.lower_bound(boost::make_tuple(itr->id, validator_id_type()));
            while (vitr != vidx.end() && vitr->account == itr->id) {
                results.back().validator_votes.insert(_db.get(vitr->validator).owner);
                ++vitr;
            }
        }
        else {
            wlog("database_api: No such account with name \"${name}\" in account index", ("name", name) );
        }
    }

    return results;
}

DEFINE_API(plugin, lookup_account_names) {
    CHECK_ARG_SIZE(1)
    return my->database().with_weak_read_lock([&]() {
        return my->lookup_account_names(args.args->at(0).as<vector<std::string> >());
    });
}

std::vector<optional<account_api_object>> plugin::api_impl::lookup_account_names(
    const std::vector<std::string> &account_names
) const {
    std::vector<optional<account_api_object>> result;
    result.reserve(account_names.size());

    for (auto &name : account_names) {
        auto itr = database().find<account_object, by_name>(name);

        if (itr) {
            result.push_back(account_api_object(*itr, database()));
        } else {
            result.push_back(optional<account_api_object>());
        }
    }

    return result;
}

DEFINE_API(plugin, lookup_accounts) {
    CHECK_ARG_SIZE(2)
    account_name_type lower_bound_name = args.args->at(0).as<account_name_type>();
    uint32_t limit = args.args->at(1).as<uint32_t>();
    return my->database().with_weak_read_lock([&]() {
        return my->lookup_accounts(lower_bound_name, limit);
    });
}

std::set<std::string> plugin::api_impl::lookup_accounts(
    const std::string &lower_bound_name,
        uint32_t limit
) const {
    FC_ASSERT(limit <= 1000);
    const auto &accounts_by_name = database().get_index<account_index>().indices().get<by_name>();
    std::set<std::string> result;

    for (auto itr = accounts_by_name.lower_bound(lower_bound_name);
            limit-- && itr != accounts_by_name.end(); ++itr) {
        result.insert(itr->name);
    }

    return result;
}

DEFINE_API(plugin, get_accounts_on_sale) {
    FC_ASSERT(args.args->size() == 2 || args.args->size() == 3,
              "Expected 2-3 arguments, was ${n}", ("n", args.args->size()));
    uint32_t from = args.args->at(0).as<uint32_t>();
    uint32_t limit = args.args->at(1).as<uint32_t>();
    // Optional 3rd arg: only return accounts whose name starts with this prefix. Matched by
    // walking the by_name index over the prefix range — not by filtering every on-sale account.
    std::string name_prefix = args.args->size() > 2 ? args.args->at(2).as<std::string>() : std::string();
    FC_ASSERT(limit <= 1000);
    return my->database().with_weak_read_lock([&]() {
        std::vector<account_on_sale_api_object> result;

        result.reserve(limit);

        if(!name_prefix.empty()){
            const auto &idx = my->database().get_index<account_index>().indices().get<by_name>();
            auto itr = idx.lower_bound(name_prefix);
            uint32_t scanned = 0;
            while(from>0 && itr != idx.end() && name_has_prefix(*itr, name_prefix) && scanned < MAX_MARKET_PREFIX_SCAN){
                ++scanned;
                if(itr->account_on_sale == true && itr->account_on_sale_start_time <= my->database().head_block_time()){
                    from--;
                }
                ++itr;
            }
            while (result.size() < limit && itr != idx.end() && name_has_prefix(*itr, name_prefix) && scanned < MAX_MARKET_PREFIX_SCAN) {
                ++scanned;
                if(itr->account_on_sale == true && itr->account_on_sale_start_time <= my->database().head_block_time()){
                    result.push_back(account_object(*itr));
                }
                ++itr;
            }
            if(scanned >= MAX_MARKET_PREFIX_SCAN){
                wlog("get_accounts_on_sale: prefix '${p}' hit the ${n}-account scan cap, results truncated",
                     ("p", name_prefix)("n", MAX_MARKET_PREFIX_SCAN));
            }
            return result;
        }

        const auto &idx = my->database().get_index<account_index>().indices().get<by_account_on_sale>();
        auto itr = idx.lower_bound(true);
        while(from>0 && itr != idx.end() && itr->account_on_sale == true){
            ++itr;
            if(itr->account_on_sale_start_time <= my->database().head_block_time()){
                from--;
            }
        }
        while (result.size() < limit && itr != idx.end() && itr->account_on_sale == true) {
            if(itr->account_on_sale_start_time <= my->database().head_block_time()){
                result.push_back(account_object(*itr));
            }
            ++itr;
        }
        return result;
    });
}

DEFINE_API(plugin, get_accounts_on_auction) {
    FC_ASSERT(args.args->size() == 2 || args.args->size() == 3,
              "Expected 2-3 arguments, was ${n}", ("n", args.args->size()));
    uint32_t from = args.args->at(0).as<uint32_t>();
    uint32_t limit = args.args->at(1).as<uint32_t>();
    std::string name_prefix = args.args->size() > 2 ? args.args->at(2).as<std::string>() : std::string();
    FC_ASSERT(limit <= 1000);
    return my->database().with_weak_read_lock([&]() {
        std::vector<account_on_sale_api_object> result;

        result.reserve(limit);

        if(!name_prefix.empty()){
            const auto &idx = my->database().get_index<account_index>().indices().get<by_name>();
            auto itr = idx.lower_bound(name_prefix);
            uint32_t scanned = 0;
            while(from>0 && itr != idx.end() && name_has_prefix(*itr, name_prefix) && scanned < MAX_MARKET_PREFIX_SCAN){
                ++scanned;
                if(itr->account_on_sale == true && itr->account_on_sale_start_time >= my->database().head_block_time()
                   && itr->target_buyer == ""){
                    from--;
                }
                ++itr;
            }
            while (result.size() < limit && itr != idx.end() && name_has_prefix(*itr, name_prefix) && scanned < MAX_MARKET_PREFIX_SCAN) {
                ++scanned;
                if(itr->account_on_sale == true && itr->account_on_sale_start_time >= my->database().head_block_time()
                   && itr->target_buyer == ""){
                    result.push_back(account_object(*itr));
                }
                ++itr;
            }
            if(scanned >= MAX_MARKET_PREFIX_SCAN){
                wlog("get_accounts_on_auction: prefix '${p}' hit the ${n}-account scan cap, results truncated",
                     ("p", name_prefix)("n", MAX_MARKET_PREFIX_SCAN));
            }
            return result;
        }

        const auto &idx = my->database().get_index<account_index>().indices().get<by_account_on_sale>();
        auto itr = idx.lower_bound(true);
        while(from>0 && itr != idx.end() && itr->account_on_sale == true){
            ++itr;
            if(itr->account_on_sale_start_time >= my->database().head_block_time()){
                if(itr->target_buyer == ""){
                    from--;
                }
            }
        }
        while (result.size() < limit && itr != idx.end() && itr->account_on_sale == true) {
            if(itr->account_on_sale_start_time >= my->database().head_block_time()){
                if(itr->target_buyer == ""){
                    result.push_back(account_object(*itr));
                }
            }
            ++itr;
        }
        return result;
    });
}

DEFINE_API(plugin, get_subaccounts_on_sale) {
    FC_ASSERT(args.args->size() == 2 || args.args->size() == 3,
              "Expected 2-3 arguments, was ${n}", ("n", args.args->size()));
    uint32_t from = args.args->at(0).as<uint32_t>();
    uint32_t limit = args.args->at(1).as<uint32_t>();
    std::string name_prefix = args.args->size() > 2 ? args.args->at(2).as<std::string>() : std::string();
    FC_ASSERT(limit <= 1000);
    return my->database().with_weak_read_lock([&]() {
        std::vector<subaccount_on_sale_api_object> result;

        result.reserve(limit);

        if(!name_prefix.empty()){
            const auto &idx = my->database().get_index<account_index>().indices().get<by_name>();
            auto itr = idx.lower_bound(name_prefix);
            uint32_t scanned = 0;
            while(from>0 && itr != idx.end() && name_has_prefix(*itr, name_prefix) && scanned < MAX_MARKET_PREFIX_SCAN){
                ++scanned;
                if(itr->subaccount_on_sale == true){
                    from--;
                }
                ++itr;
            }
            while (result.size() < limit && itr != idx.end() && name_has_prefix(*itr, name_prefix) && scanned < MAX_MARKET_PREFIX_SCAN) {
                ++scanned;
                if(itr->subaccount_on_sale == true){
                    result.push_back(account_object(*itr));
                }
                ++itr;
            }
            if(scanned >= MAX_MARKET_PREFIX_SCAN){
                wlog("get_subaccounts_on_sale: prefix '${p}' hit the ${n}-account scan cap, results truncated",
                     ("p", name_prefix)("n", MAX_MARKET_PREFIX_SCAN));
            }
            return result;
        }

        const auto &idx = my->database().get_index<account_index>().indices().get<by_subaccount_on_sale>();
        auto itr = idx.lower_bound(true);
        while(from>0 && itr != idx.end() && itr->subaccount_on_sale == true){
            ++itr;
            from--;
        }
        while (result.size() < limit && itr != idx.end() && itr->subaccount_on_sale == true) {
            result.push_back(account_object(*itr));
            ++itr;
        }
        return result;
    });
}

DEFINE_API(plugin, get_account_count) {
    return my->database().with_weak_read_lock([&]() {
        return my->get_account_count();
    });
}

uint64_t plugin::api_impl::get_account_count() const {
    return database().get_index<account_index>().indices().size();
}

DEFINE_API(plugin, get_master_history) {
    CHECK_ARG_SIZE(1)
    auto account = args.args->at(0).as<string>();
    return my->database().with_weak_read_lock([&]() {
        std::vector<master_authority_history_api_object> results;
        const auto &hist_idx = my->database().get_index<master_authority_history_index>().indices().get<
                by_account>();
        auto itr = hist_idx.lower_bound(account);

        while (itr != hist_idx.end() && itr->account == account) {
            results.push_back(master_authority_history_api_object(*itr));
            ++itr;
        }

        return results;
    });
}

DEFINE_API(plugin, get_recovery_request) {
    CHECK_ARG_SIZE(1)
    auto account = args.args->at(0).as<account_name_type>();
    return my->database().with_weak_read_lock([&]() {
        optional<account_recovery_request_api_object> result;

        const auto &rec_idx = my->database().get_index<account_recovery_request_index>().indices().get<
                by_account>();
        auto req = rec_idx.find(account);

        if (req != rec_idx.end()) {
            result = account_recovery_request_api_object(*req);
        }

        return result;
    });
}

DEFINE_API(plugin, get_escrow) {
    CHECK_ARG_SIZE(2)
    auto from = args.args->at(0).as<account_name_type>();
    auto escrow_id = args.args->at(1).as<uint32_t>();
    return my->database().with_weak_read_lock([&]() {
        optional<escrow_api_object> result;

        try {
            result = my->database().get_escrow(from, escrow_id);
        } catch (...) {
        }

        return result;
    });
}

std::vector<withdraw_route> plugin::api_impl::get_withdraw_routes(
    std::string account,
    withdraw_route_type type
) const {
    std::vector<withdraw_route> result;

    const auto &acc = database().get_account(account);

    if (type == outgoing || type == all) {
        const auto &by_route = database().get_index<withdraw_vesting_route_index>().indices().get<
                by_withdraw_route>();
        auto route = by_route.lower_bound(acc.id);

        while (route != by_route.end() && route->from_account == acc.id) {
            withdraw_route r;
            r.from_account = account;
            r.to_account = database().get(route->to_account).name;
            r.percent = route->percent;
            r.auto_vest = route->auto_vest;

            result.push_back(r);

            ++route;
        }
    }

    if (type == incoming || type == all) {
        const auto &by_dest = database().get_index<withdraw_vesting_route_index>().indices().get<by_destination>();
        auto route = by_dest.lower_bound(acc.id);

        while (route != by_dest.end() && route->to_account == acc.id) {
            withdraw_route r;
            r.from_account = database().get(route->from_account).name;
            r.to_account = account;
            r.percent = route->percent;
            r.auto_vest = route->auto_vest;

            result.push_back(r);

            ++route;
        }
    }

    return result;
}


DEFINE_API(plugin, get_withdraw_routes) {
    FC_ASSERT(args.args->size() == 1 || args.args->size() == 2, "Expected 1-2 arguments, was ${n}",
                ("n", args.args->size()));
    auto account = args.args->at(0).as<string>();
    auto type = args.args->at(1).as<withdraw_route_type>();
    return my->database().with_weak_read_lock([&]() {
        return my->get_withdraw_routes(account, type);
    });
}


//////////////////////////////////////////////////////////////////////
//                                                                  //
// Authority / validation                                           //
//                                                                  //
//////////////////////////////////////////////////////////////////////

DEFINE_API(plugin, get_transaction_hex) {
    CHECK_ARG_SIZE(1)
    auto trx = args.args->at(0).as<signed_transaction>();
    return my->database().with_weak_read_lock([&]() {
        return my->get_transaction_hex(trx);
    });
}

std::string plugin::api_impl::get_transaction_hex(const signed_transaction &trx) const {
    return fc::to_hex(fc::raw::pack(trx));
}

DEFINE_API(plugin, get_required_signatures) {
    CHECK_ARG_SIZE(2)
    auto trx = args.args->at(0).as<signed_transaction>();
    auto available_keys = args.args->at(1).as<flat_set<public_key_type>>();
    return my->database().with_weak_read_lock([&]() {
        return my->get_required_signatures(trx, available_keys);
    });
}

std::set<public_key_type> plugin::api_impl::get_required_signatures(
    const signed_transaction &trx,
    const flat_set<public_key_type> &available_keys
) const {
    const auto signed_keys = trx.get_signature_keys(CHAIN_ID);
    const auto get_active = [&](const account_name_type& n) {
        return authority(database().get<account_authority_object, by_account>(n).active);
    };
    const auto get_master = [&](const account_name_type& n) {
        return authority(database().get<account_authority_object, by_account>(n).master);
    };
    const auto get_regular = [&](const account_name_type& n) {
        return authority(database().get<account_authority_object, by_account>(n).regular);
    };
    // Discovery is not transaction acceptance: independent missing authorities
    // must not discard usable contributions. Agent checks remain top-level only.
    const auto delegated = [&](const account_name_type& principal, bool regular, sign_state& state) {
        for (const auto& op : trx.operations) {
            flat_set<account_name_type> active, master, regular_auths;
            std::vector<authority> other;
            operation_get_required_authorities(op, active, master, regular_auths, other);
            if (!(regular ? regular_auths : active).count(principal)) continue;
            bool covered = false;
            const auto& idx = database().get_index<agent_permission_index>().indices().get<by_permission_account>();
            for (auto it = idx.lower_bound(boost::make_tuple(principal));
                 it != idx.end() && it->account == principal; ++it)
                if (graphene::chain::agent_operation_allowed(database(), op, principal, it->agent_key) &&
                    state.signed_by(it->agent_key)) {
                    covered = true;
                    break;
                }
            if (!covered) return false;
        }
        return true;
    };
    auto result = trx.get_required_signatures(CHAIN_ID, available_keys,
        get_active, get_master, get_regular, CHAIN_MAX_SIG_CHECK_DEPTH,
        [&](const account_name_type& n, sign_state& s) { return delegated(n, false, s); },
        [&](const account_name_type& n, sign_state& s) { return delegated(n, true, s); });
    for (const auto& key : signed_keys) result.erase(key);
    return result;
}

DEFINE_API(plugin, get_potential_signatures) {
    CHECK_ARG_SIZE(1)
    return my->database().with_weak_read_lock([&]() {
        return my->get_potential_signatures(args.args->at(0).as<signed_transaction>());
    });
}

std::set<public_key_type> plugin::api_impl::get_potential_signatures(const signed_transaction &trx) const {
    //   wdump((trx));
    std::set<public_key_type> result;
    // Discovery must include ordinary active/master fallback for regular
    // transactions, not just the first regular getter visited by the legacy helper.
    const auto collect = [&](const account_name_type& account, int role) {
        const auto& row = database().get<account_authority_object, by_account>(account);
        const authority auth(role == 0 ? row.active : role == 1 ? row.master : row.regular);
        for (const auto& key : auth.get_keys()) result.insert(key);
        return auth;
    };
    flat_set<account_name_type> required_active, required_master, required_regular;
    std::vector<authority> required_other;
    trx.get_required_authorities(required_active, required_master, required_regular, required_other);
    for (const auto& account : required_active) { collect(account, 0); collect(account, 1); }
    for (const auto& account : required_master) collect(account, 1);
    for (const auto& account : required_regular) {
        collect(account, 2); collect(account, 0); collect(account, 1);
    }
    // Candidate discovery must keep walking ordinary nested authorities even
    // when an independent explicit key authority is currently unsatisfied.
    // The legacy discovery helper does not stop at missing-authority errors.
    trx.get_required_signatures(CHAIN_ID, flat_set<public_key_type>(),
        [&](const account_name_type& n) { return collect(n, 0); },
        [&](const account_name_type& n) { return collect(n, 1); },
        [&](const account_name_type& n) { return collect(n, 2); },
        CHAIN_MAX_SIG_CHECK_DEPTH);
    // Explicit key authorities do not invoke an account getter.
    for (const auto& auth : required_other)
        for (const auto& key : auth.get_keys()) result.insert(key);

    if (database().has_hardfork(CHAIN_HARDFORK_15)) {
        const auto& idx = database().get_index<agent_permission_index>().indices().get<by_permission_account>();
        for (const auto& op : trx.operations) {
            flat_set<account_name_type> active, master, regular;
            std::vector<authority> other;
            operation_get_required_authorities(op, active, master, regular, other);
            active.insert(regular.begin(), regular.end());
            for (const auto& principal : active) {
                for (auto it = idx.lower_bound(boost::make_tuple(principal));
                     it != idx.end() && it->account == principal; ++it)
                    if (graphene::chain::agent_operation_allowed(database(), op, principal, it->agent_key))
                        result.insert(it->agent_key);
            }
        }
    }
    return result;
}

DEFINE_API(plugin, verify_authority) {
    CHECK_ARG_SIZE(1)
    return my->database().with_weak_read_lock([&]() {
        return my->verify_authority(args.args->at(0).as<signed_transaction>());
    });
}

bool plugin::api_impl::verify_authority(const signed_transaction &trx) const {
    graphene::chain::verify_agent_transaction(database(), trx, trx.get_signature_keys(CHAIN_ID));
    return true;
}

DEFINE_API(plugin, verify_account_authority) {
    CHECK_ARG_SIZE(2)
    return my->database().with_weak_read_lock([&]() {
        return my->verify_account_authority(args.args->at(0).as<account_name_type>(),
                                            args.args->at(1).as<flat_set<public_key_type> >());
    });
}

bool plugin::api_impl::verify_account_authority(
    const std::string &name,
    const flat_set<public_key_type> &keys
) const {
    FC_ASSERT(name.size() > 0);
    auto account = database().find<account_object, by_name>(name);
    FC_ASSERT(account, "no such account");

    /// reuse trx.verify_authority by creating a dummy transfer
    signed_transaction trx;
    transfer_operation op;
    op.from = account->name;
    trx.operations.emplace_back(op);

    return verify_authority(trx);
}

//vector<vesting_delegation_api_obj> get_vesting_delegations(string account, string from, uint32_t limit, delegations_type type = delegated) const;
DEFINE_API(plugin, get_vesting_delegations) {
    size_t n_args = args.args->size();
    CHECK_ARGS_COUNT(2, 4);
    auto account = args.args->at(0).as<string>();
    auto from = args.args->at(1).as<string>();
    auto limit = n_args >= 3 ? args.args->at(2).as<uint32_t>() : 100;
    auto type = n_args >= 4 ? args.args->at(3).as<delegations_type>() : delegated;
    bool sent = type == delegated;
    FC_ASSERT(limit <= 1000);

    vector<vesting_delegation_api_object> result;
    result.reserve(limit);
    return my->database().with_weak_read_lock([&]() {
        auto fill_result = [&](const auto& idx) {
            auto i = idx.lower_bound(std::make_tuple(account, from));
            while (result.size() < limit && i != idx.end() && account == (sent ? i->delegator : i->delegatee)) {
                result.push_back(*i);
                ++i;
            }
        };
        if (sent)
            fill_result(my->database().get_index<vesting_delegation_index, by_delegation>());
        else
            fill_result(my->database().get_index<vesting_delegation_index, by_received>());
        return result;
    });
}

//vector<vesting_delegation_expiration_api_obj> get_expiring_vesting_delegations(string account, time_point_sec from, uint32_t limit = 100) const;
DEFINE_API(plugin, get_expiring_vesting_delegations) {
    size_t n_args = args.args->size();
    CHECK_ARGS_COUNT(2, 3);
    auto account = args.args->at(0).as<string>();
    auto from = args.args->at(1).as<time_point_sec>();
    uint32_t limit = n_args >= 3 ? args.args->at(2).as<uint32_t>() : 100;
    FC_ASSERT(limit <= 1000);

    return my->database().with_weak_read_lock([&]() {
        vector<vesting_delegation_expiration_api_object> result;
        result.reserve(limit);
        const auto& idx = my->database().get_index<vesting_delegation_expiration_index, by_account_expiration>();
        auto itr = idx.lower_bound(std::make_tuple(account, from));
        while (result.size() < limit && itr != idx.end() && itr->delegator == account) {
            result.push_back(*itr);
            ++itr;
        }
        return result;
    });
}

DEFINE_API(plugin, get_database_info) {
    CHECK_ARG_SIZE(0);

    // read lock doesn't seem needed...

    database_info info;
    auto& db = my->database();

    info.free_size = db.free_memory();
    info.total_size = db.max_memory();
    info.reserved_size = db.reserved_memory();
    info.used_size = info.total_size - info.free_size - info.reserved_size;

    info.index_list.reserve(db.index_list_size());

    for (auto it = db.index_list_begin(), et = db.index_list_end(); et != it; ++it) {
        info.index_list.push_back({(*it)->name(), (*it)->size()});
    }

    return info;
}

std::vector<proposal_api_object> plugin::api_impl::get_proposed_transactions(
    const std::string& a, uint32_t from, uint32_t limit
) const {
    std::vector<proposal_api_object> result;
    std::set<proposal_object_id_type> id_set;
    result.reserve(limit);

    // list of published proposals
    {
        auto& idx = database().get_index<proposal_index>().indices().get<by_account>();
        auto itr = idx.lower_bound(a);

        for (; idx.end() != itr && itr->author == a && result.size() < limit; ++itr) {
            id_set.insert(itr->id);
            if (id_set.size() >= from) {
                result.emplace_back(*itr);
            }
        }
    }

    // list of requested proposals
    if (result.size() < limit) {
        auto& idx = database().get_index<required_approval_index>().indices().get<by_account>();
        auto& pidx = database().get_index<proposal_index>().indices().get<by_id>();
        auto itr = idx.lower_bound(a);

        for (; idx.end() != itr && itr->account == a && result.size() < limit; ++itr) {
            if (!id_set.count(itr->proposal)) {
                id_set.insert(itr->proposal);
                auto pitr = pidx.find(itr->proposal);
                if (pidx.end() != pitr && id_set.size() >= from) {
                    result.emplace_back(*pitr);
                }
            }
        }
    }

    return result;
}

DEFINE_API(plugin, get_proposed_transactions) {
    CHECK_ARG_SIZE(3);
    auto account = args.args->at(0).as<string>();
    auto from = args.args->at(1).as<uint32_t>();
    auto limit = args.args->at(2).as<uint32_t>();
    FC_ASSERT(limit <= 100);

    return my->database().with_weak_read_lock([&]() {
        return my->get_proposed_transactions(account, from, limit);
    });
}

DEFINE_API(plugin, get_agent_permissions) {
    CHECK_ARG_SIZE(1);
    auto account = args.args->at(0).as<string>();

    return my->database().with_weak_read_lock([&]() {
        std::vector<agent_permission_api_object> result;
        const auto& db = my->database();
        const auto now = db.head_block_time();
        // At most CHAIN_AGENT_MAX_PER_ACCOUNT rows per principal (the cap is consensus), so no paging.
        const auto& idx = db.get_index<agent_permission_index>().indices().get<by_permission_account>();
        for (auto itr = idx.lower_bound(boost::make_tuple(account_name_type(account))); itr != idx.end() && itr->account == account; ++itr) {
            result.emplace_back(*itr, now);
        }
        return result;
    });
}

// HF15 key history, oldest first. args: account, from (row id to start at, 0 = first), limit (<= 1000).
DEFINE_API(plugin, get_key_history) {
    CHECK_ARG_SIZE(3);
    auto account = account_name_type(args.args->at(0).as<string>());
    auto from = args.args->at(1).as<uint64_t>();
    auto limit = args.args->at(2).as<uint32_t>();
    FC_ASSERT(limit <= 1000, "limit must be <= 1000");

    return my->database().with_weak_read_lock([&]() {
        std::vector<key_history_api_object> result;
        const auto& db = my->database();
        // by_account_role orders by (account, role, id); callers want one timeline, so collect the
        // account's rows (bounded: every change is rate-limited) and sort by id.
        const auto& idx = db.get_index<key_history_index>().indices().get<by_account_role>();
        std::vector<const key_history_object*> rows;
        for (auto itr = idx.lower_bound(boost::make_tuple(account)); itr != idx.end() && itr->account == account; ++itr) {
            if (itr->id._id >= int64_t(from)) rows.push_back(&*itr);
        }
        std::sort(rows.begin(), rows.end(), [](auto a, auto b) { return a->id < b->id; });
        for (size_t i = 0; i < rows.size() && result.size() < limit; ++i) result.emplace_back(*rows[i]);
        return result;
    });
}

// HF15 key history: who held `key` and until when. args: key, limit (<= 1000).
DEFINE_API(plugin, get_key_history_by_key) {
    CHECK_ARG_SIZE(2);
    auto key = args.args->at(0).as<public_key_type>();
    auto limit = args.args->at(1).as<uint32_t>();
    FC_ASSERT(limit <= 1000, "limit must be <= 1000");

    return my->database().with_weak_read_lock([&]() {
        std::vector<key_history_api_object> result;
        const auto& idx = my->database().get_index<key_history_index>().indices().get<by_key>();
        for (auto itr = idx.lower_bound(boost::make_tuple(key)); itr != idx.end() && itr->key == key && result.size() < limit; ++itr) {
            result.emplace_back(*itr);
        }
        return result;
    });
}

void plugin::plugin_initialize(const boost::program_options::variables_map &options) {
    ilog("database_api plugin: plugin_initialize() begin");
    my = std::make_unique<api_impl>();
    JSON_RPC_REGISTER_API(plugin_name)
    my->_applied_block_conn = my->database().applied_block.connect([this](const protocol::signed_block &) {
        this->clear_block_applied_callback();
    });
    ilog("database_api plugin: plugin_initialize() end");
}

void plugin::plugin_startup() {
    my->startup();
}

void plugin::plugin_shutdown() {
    if (my) {
        my->_applied_block_conn.disconnect();
    }
}

} } } // graphene::plugins::database_api
