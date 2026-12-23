#pragma once

#include <cstdint>

#include "coldcore/flash.hpp"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

// Milliseconds since boot. 64 bit, never adjusted by time synchronisation.
inline uint64_t uptime_ms() { return static_cast<uint64_t>(esp_timer_get_time()) / 1000; }

// FreeRTOS mutex with priority inheritance: when the sampler waits for the
// comms task, the comms task runs at the sampler's priority until it is done.
class RtosLock final : public csm::Lock {
public:
    RtosLock() : handle_(xSemaphoreCreateMutexStatic(&storage_)) {}
    void lock() override { xSemaphoreTake(handle_, portMAX_DELAY); }
    void unlock() override { xSemaphoreGive(handle_); }

private:
    StaticSemaphore_t storage_;
    SemaphoreHandle_t handle_;
};

template <uint32_t StackBytes>
struct StaticTask {
    StackType_t stack[StackBytes / sizeof(StackType_t)];
    StaticTask_t control;

    TaskHandle_t start(TaskFunction_t entry, const char* name, void* argument, UBaseType_t priority,
                       BaseType_t core) {
        return xTaskCreateStaticPinnedToCore(entry, name, sizeof stack / sizeof stack[0], argument,
                                             priority, stack, &control, core);
    }
};
