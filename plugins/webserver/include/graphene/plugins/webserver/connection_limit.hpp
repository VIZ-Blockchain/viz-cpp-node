#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace graphene { namespace plugins { namespace webserver { namespace detail {

    /**
     * Open connections per client IP.
     *
     * A connection is counted when it is admitted and released when the transport reports it
     * closed or failed. close() of a handle that was never admitted does nothing, so it can be
     * called from every end-of-connection path.
     */
    template<typename Handle, typename Less = std::owner_less<Handle>>
    class connection_limit final {
    public:
        /// @return false, and nothing is counted, if `ip` already has `max` open connections.
        bool open(const Handle &handle, const std::string &ip, uint32_t max) {
            std::lock_guard<std::mutex> guard(_mutex);
            if (_ip_of.count(handle)) {
                return true;
            }
            auto &count = _open[ip];
            if (count >= max) {
                if (count == 0) _open.erase(ip);
                return false;
            }
            ++count;
            _ip_of.emplace(handle, ip);
            return true;
        }

        void close(const Handle &handle) {
            std::lock_guard<std::mutex> guard(_mutex);
            auto it = _ip_of.find(handle);
            if (it == _ip_of.end()) {
                return;
            }
            auto counted = _open.find(it->second);
            if (counted != _open.end() && --counted->second == 0) {
                _open.erase(counted);
            }
            _ip_of.erase(it);
        }

        uint32_t open_count(const std::string &ip) const {
            std::lock_guard<std::mutex> guard(_mutex);
            auto it = _open.find(ip);
            return it == _open.end() ? 0 : it->second;
        }

    private:
        mutable std::mutex _mutex;
        std::unordered_map<std::string, uint32_t> _open;
        std::map<Handle, std::string, Less> _ip_of;
    };

} } } } // graphene::plugins::webserver::detail
