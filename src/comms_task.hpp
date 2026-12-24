#pragma once

#include <atomic>

#include "coldcore/uplink.hpp"
#include "config_service.hpp"
#include "mqtt_transport.hpp"
#include "rtos.hpp"
#include "status.hpp"

// Everything that talks to the network. May block for as long as the network
// does; the sampler never waits for it except for the length of one flash
// operation.
class CommsTask {
public:
    static constexpr uint32_t kStackBytes = 5120;
    static constexpr UBaseType_t kPriority = 5;
    static constexpr BaseType_t kCore = 0;
    static constexpr uint64_t kStatusPeriodMs = 60000;

    CommsTask(csm::Uplink& uplink, MqttTransport& transport, ConfigService& config,
              const StatusSources& sources)
        : uplink_(uplink), transport_(transport), config_(config), sources_(sources) {}

    TaskHandle_t start();
    void set_console_task(TaskHandle_t task) { console_ = task; }

    // Renders the same document that is published. For the serial console.
    size_t status(char* out, size_t size);

    // The configuration was changed by another task. Publishes the new one.
    void on_config_changed() { config_changed_ = true; }

private:
    void run();
    void handle_config();
    void publish_config_state(const char* error);

    csm::Uplink& uplink_;
    MqttTransport& transport_;
    ConfigService& config_;
    const StatusSources& sources_;
    StaticTask<kStackBytes> storage_;
    TaskHandle_t task_ = nullptr;
    TaskHandle_t console_ = nullptr;
    std::atomic<bool> config_changed_{false};
    char buffer_[kStatusMax];
};
