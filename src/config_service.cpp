#include "config_service.hpp"

#include <cstdio>
#include <mutex>

bool ConfigService::apply(std::string_view text, char* error, size_t error_size) {
    std::lock_guard guard(lock_);
    csm::Config next = config_;
    if (!csm::apply_config(text, next, error, error_size)) return false;
    // A retained configuration message arrives again on every connection.
    if (next == config_) return true;
    if (!sampler_.post_config(next)) {
        std::snprintf(error, error_size, "sampler busy, try again");
        return false;
    }
    config_ = next;
    if (!settings_.save_config(next)) {
        std::snprintf(error, error_size, "in use, but not saved: NVS write failed");
        return false;
    }
    return true;
}

csm::Config ConfigService::current() {
    std::lock_guard guard(lock_);
    return config_;
}
