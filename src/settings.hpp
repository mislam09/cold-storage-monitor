#pragma once

#include <cstddef>
#include <cstdint>

#include "coldcore/config.hpp"

// Values kept in NVS. NVS checks its own entries by CRC and survives a power cut
// during a write, so nothing is duplicated here.
class Settings {
public:
    static constexpr size_t kTextMax = 128;

    // Erases NVS if it cannot be opened. The device then runs with defaults,
    // which `was_reset` reports.
    void open();
    bool was_reset() const { return was_reset_; }

    // Unique as long as either NVS or the logs survive.
    uint32_t next_boot(uint32_t newest_boot_in_logs);

    // Starts in a row that followed a crash, this one included.
    uint32_t count_crashes(bool crashed);
    void forget_crashes();

    csm::Config load_config();
    bool save_config(const csm::Config& config);

    // Returns false and an empty string if the key is not set.
    bool get(const char* key, char (&out)[kTextMax]);
    bool set(const char* key, const char* value);

private:
    uint32_t handle_ = 0;
    bool was_reset_ = false;
};
