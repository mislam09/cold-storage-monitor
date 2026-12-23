#pragma once

#include <cstddef>
#include <string_view>

#include "coldcore/config.hpp"
#include "rtos.hpp"
#include "sampler_task.hpp"
#include "settings.hpp"

// The one place where the configuration changes. MQTT and the serial console
// both go through apply().
class ConfigService {
public:
    ConfigService(Settings& settings, Sampler& sampler) : settings_(settings), sampler_(sampler) {}

    void load() { config_ = settings_.load_config(); }

    // Validates, hands the result to the sampler and saves it.
    bool apply(std::string_view text, char* error, size_t error_size);
    csm::Config current();

private:
    Settings& settings_;
    Sampler& sampler_;
    RtosLock lock_;
    csm::Config config_;
};
