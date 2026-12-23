#pragma once

#include "comms_task.hpp"
#include "config_service.hpp"
#include "rtos.hpp"
#include "settings.hpp"

// Line-based commands on UART0, for commissioning a device without a network.
class ConsoleTask {
public:
    static constexpr uint32_t kStackBytes = 6144;  // holds one status document
    static constexpr UBaseType_t kPriority = 2;
    static constexpr BaseType_t kCore = 0;

    ConsoleTask(Settings& settings, ConfigService& config, CommsTask& comms)
        : settings_(settings), config_(config), comms_(comms) {}

    TaskHandle_t start();

private:
    static constexpr size_t kLineMax = 256;

    void run();
    void execute(char* line);
    void store(const char* key, const char* value);

    Settings& settings_;
    ConfigService& config_;
    CommsTask& comms_;
    StaticTask<kStackBytes> storage_;
};
