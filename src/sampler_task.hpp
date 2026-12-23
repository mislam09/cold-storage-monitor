#pragma once

#include <cstdint>

#include "coldcore/ds18b20.hpp"
#include "coldcore/monitor.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "rtos.hpp"

// What other tasks may know about the sampler.
struct SamplerSnapshot {
    csm::Reading last;
    bool has_reading = false;
    csm::AlertState alerts;
    uint32_t unsaved = 0;
    uint32_t missed_samples = 0;
    uint32_t clock_epoch_s = 0;
};

// Reads the sensor on a fixed schedule and hands every sample to the Monitor.
// There is no queue between sampling and flash: a reading is stored before the
// task sleeps again, whatever the network does.
class Sampler {
public:
    static constexpr uint32_t kStackBytes = 4096;
    static constexpr UBaseType_t kPriority = 10;  // above everything that talks to the network
    static constexpr BaseType_t kCore = 1;        // Wi-Fi and lwIP run on core 0

    Sampler(csm::Monitor& monitor, csm::OneWireBus& bus) : monitor_(monitor), sensor_(bus) {}

    // `on_stored` runs in the sampler task after every stored record and must
    // not block.
    void start(void (*on_stored)());
    TaskHandle_t task() const { return task_; }

    // Both return false if the command queue stays full. A lost time sync is
    // repeated by SNTP; a refused configuration is reported to its sender.
    bool post_config(const csm::Config& config);
    bool post_time(uint64_t up_ms, int64_t epoch_ms);

    SamplerSnapshot snapshot();

private:
    struct Command {
        enum class Kind : uint8_t { kConfig, kTime } kind;
        csm::Config config;
        uint64_t up_ms;
        int64_t epoch_ms;
    };
    static constexpr UBaseType_t kQueueLength = 4;

    void run();
    void wait_until(uint64_t& due_ms);
    void sample();
    void publish_snapshot();

    csm::Monitor& monitor_;
    csm::Ds18b20 sensor_;
    StaticTask<kStackBytes> storage_;
    TaskHandle_t task_ = nullptr;
    void (*on_stored_)() = nullptr;
    StaticQueue_t queue_control_;
    uint8_t queue_storage_[kQueueLength * sizeof(Command)];
    QueueHandle_t queue_ = nullptr;
    RtosLock snapshot_lock_;
    SamplerSnapshot snapshot_;
    uint64_t last_sample_ms_ = 0;
    uint32_t missed_samples_ = 0;
};
