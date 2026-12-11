/*
 * Copyright (c) 2026 VIZ contributors
 *
 * Has an auto-disable landed?
 *
 * The periodic check reads the COMMITTED signing key. After an auto-disable that key is still
 * set until the disable is included in a block: the local apply only reaches pending state,
 * and it can fail. A present key therefore means one of three things, and only the first is
 * a restore:
 *   - the disable landed (the key was seen null) and the key is back: restored;
 *   - the disable is still in flight (not expired): nothing is known yet;
 *   - the disable expired without landing: it can no longer be included.
 *
 * Pure state -> verdict, kept apart so tests drive it (see restore_backoff.hpp).
 */
#pragma once

#include <cstdint>
#include <map>
#include <string>

namespace graphene {
namespace plugins {
namespace validator_guard {

class disable_confirmation {
public:
    enum class key_present { restored, in_flight, expired };

    /// A disable for @p name was sent (or re-sent) with transaction expiration @p expires.
    void on_disable_sent(const std::string& name, int64_t expires) { _unconfirmed[name] = expires; }

    /// The committed key of @p name is null: whatever was sent has landed.
    void on_null_key(const std::string& name) { _unconfirmed.erase(name); }

    /// The committed key of @p name is present at @p now.
    key_present on_key_present(const std::string& name, int64_t now) {
        auto it = _unconfirmed.find(name);
        if (it == _unconfirmed.end()) return key_present::restored;
        if (now <= it->second) return key_present::in_flight;
        _unconfirmed.erase(it);
        return key_present::expired;
    }

private:
    std::map<std::string, int64_t> _unconfirmed;   // validator -> expiration of the last disable sent
};

}  // namespace validator_guard
}  // namespace plugins
}  // namespace graphene
