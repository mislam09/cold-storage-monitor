#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "coldcore/record.hpp"

namespace csm {

struct Config {
    uint32_t interval_s = 60;
    MilliC high = 8000;
    MilliC low = 2000;
    MilliC hysteresis = 500;
    uint32_t delay_s = 900;
    uint32_t fault_samples = 3;
    MilliC range_min = -40000;
    MilliC range_max = 60000;
    MilliC max_rate_per_min = 10000;
    uint32_t stuck_after_s = 21600;  // 0: check disabled

    bool operator==(const Config&) const = default;
};

// After a restart the alert state is rebuilt from at most this many stored
// readings, which bounds how many samples an alert delay may span.
constexpr uint32_t kMaxReplay = 2000;

// Text form: "high_c=8.0 low_c=2.0", separated by blanks, commas, semicolons or
// line breaks. Used on MQTT, on the serial console and in NVS. Keys that are not
// named keep their value.
//
// Applies `text` to `config` as a whole or not at all. On failure `error`
// receives a message and `config` is unchanged.
bool apply_config(std::string_view text, Config& config, char* error, size_t error_size);

// Writes every key. Returns the length, or 0 if the buffer is too small.
size_t format_config(const Config& config, char* out, size_t size);

constexpr size_t kConfigTextMax = 256;

}  // namespace csm
