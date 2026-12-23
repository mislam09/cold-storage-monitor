#pragma once

#include <cstddef>
#include <cstdint>

#include "coldcore/flash_log.hpp"
#include "coldcore/uplink.hpp"
#include "sampler_task.hpp"

struct StatusSources {
    const char* device_id;
    uint32_t boot;
    bool simulated;
    bool settings_reset;
    Sampler& sampler;
    csm::FlashLog& readings;
    csm::FlashLog& events;
    const csm::Uplink& uplink;
};

struct TaskStacks {
    TaskHandle_t comms;
    TaskHandle_t console;
    TaskHandle_t mqtt;  // null while there is no session
};

constexpr size_t kStatusMax = 1536;

// Device state as JSON. The receiver uses oldest_seq and next_seq to tell
// readings that are still to come from readings that are lost.
size_t encode_status(const StatusSources& sources, const TaskStacks& stacks, uint32_t lost_events,
                     char* out, size_t size);
