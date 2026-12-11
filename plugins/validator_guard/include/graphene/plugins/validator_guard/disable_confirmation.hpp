/*
 * Copyright (c) 2026 VIZ contributors
 *
 * The auto-disable of a validator: is it disabled, how many times, and has the disable landed?
 *
 * The periodic check reads the COMMITTED signing key. After an auto-disable that key is still
 * set until the disable is included in a block: the local apply only reaches pending state,
 * and it can fail. A present key therefore means one of three things, and only the first is
 * a restore:
 *   - the disable landed (the key was seen null) and the key is back: restored;
 *   - the disable is still in flight (not expired): nothing is known yet;
 *   - the disable expired without landing: it can no longer be included.
 *
 * The third one is not forgotten at the check that first sees it. Every later check reports
 * it again, until the key is seen null or a new disable is sent: nobody restored anything, so
 * the counter of auto-disables stays. Only a restore clears the counter.
 *
 * Pure state -> verdict, kept apart so tests drive it (see restore_backoff.hpp).
 */
#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>

namespace graphene {
namespace plugins {
namespace validator_guard {

class disable_confirmation {
public:
    enum class key_present { restored, in_flight, expired };

    /// A disable for @p name was sent (or re-sent) with transaction expiration @p expires.
    /// A re-send while the validator is still marked disabled is the same disable: not counted.
    /// @return the number of auto-disables of @p name so far.
    uint32_t on_disable_sent(const std::string& name, int64_t expires) {
        _unconfirmed[name] = expires;
        if (_disabled.insert(name).second) ++_count[name];
        return _count[name];
    }

    /// The committed key of @p name is null: whatever was sent has landed.
    void on_null_key(const std::string& name) { _unconfirmed.erase(name); }

    /// The committed key of @p name is present at @p now.
    key_present on_key_present(const std::string& name, int64_t now) {
        auto it = _unconfirmed.find(name);
        if (it == _unconfirmed.end()) {
            // Landed and back (or never disabled): somebody restored it, everything starts over.
            _disabled.erase(name);
            _count.erase(name);
            return key_present::restored;
        }
        if (now <= it->second) return key_present::in_flight;   // flag and counter stay
        // Can no longer be included. A new streak is a new disable, so the flag goes; the
        // entry stays, so that the next check does not read this as a restore.
        _disabled.erase(name);
        return key_present::expired;
    }

    /// The guard is about to restore @p name itself (its count is below the limit).
    void on_auto_restore(const std::string& name) { _disabled.erase(name); }

    bool is_disabled(const std::string& name) const { return _disabled.count(name) != 0; }

    uint32_t count(const std::string& name) const {
        auto it = _count.find(name);
        return it == _count.end() ? 0 : it->second;
    }

private:
    std::set<std::string> _disabled;               // auto-disabled, not to be restored blindly
    std::map<std::string, uint32_t> _count;        // auto-disables since the last restore
    std::map<std::string, int64_t> _unconfirmed;   // validator -> expiration of the last disable not seen to land
};

}  // namespace validator_guard
}  // namespace plugins
}  // namespace graphene
