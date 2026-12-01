#define BOOST_TEST_MODULE chain_validator_confirmation
#include <boost/test/unit_test.hpp>
#include <graphene/chain/chain_objects.hpp>

#include <algorithm>
#include <cstring>
#include <new>

using graphene::chain::validator_confirmation_object;
using graphene::protocol::account_name_type;

BOOST_AUTO_TEST_CASE(new_record_clears_all_confirmation_flags) {
    // Existing storage holding true flags must be cleared on construction.
    alignas(validator_confirmation_object) unsigned char storage[sizeof(validator_confirmation_object)];
    std::memset(storage, 1, sizeof(storage));
    const auto* record = new (storage) validator_confirmation_object;
    const bool clear = std::all_of(record->current_shuffled_validators_validations.begin(),
        record->current_shuffled_validators_validations.end(), [](bool flag) { return !flag; });
    record->~validator_confirmation_object();
    BOOST_CHECK(clear);
}

BOOST_AUTO_TEST_CASE(only_assigned_validators_contribute_to_the_count) {
    validator_confirmation_object record;
    for (auto& flag : record.current_shuffled_validators_validations) {
        flag = true; // An older stored record can carry set flags for unused slots.
    }
    BOOST_CHECK_EQUAL(record.count_confirmations(), 0u);

    record.current_shuffled_validators[0] = account_name_type("alice");
    BOOST_CHECK_EQUAL(record.count_confirmations(), 1u);

    record.current_shuffled_validators_validations[0] = false;
    BOOST_CHECK_EQUAL(record.count_confirmations(), 0u);
}
