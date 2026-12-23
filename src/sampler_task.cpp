#include "sampler_task.hpp"

#include <algorithm>
#include <mutex>

#include "esp_log.h"
#include "esp_task_wdt.h"

namespace {
constexpr char kTag[] = "sampler";
constexpr uint64_t kWatchdogSliceMs = 5000;
}  // namespace

void Sampler::start(void (*on_stored)()) {
    on_stored_ = on_stored;
    queue_ = xQueueCreateStatic(kQueueLength, sizeof(Command), queue_storage_, &queue_control_);
    task_ = storage_.start([](void* self) { static_cast<Sampler*>(self)->run(); }, "sampler", this,
                           kPriority, kCore);
}

bool Sampler::post_config(const csm::Config& config) {
    const Command command{Command::Kind::kConfig, config, 0, 0};
    return xQueueSend(queue_, &command, pdMS_TO_TICKS(2000)) == pdTRUE;
}

bool Sampler::post_time(uint64_t up_ms, int64_t epoch_ms) {
    const Command command{Command::Kind::kTime, {}, up_ms, epoch_ms};
    return xQueueSend(queue_, &command, 0) == pdTRUE;
}

void Sampler::run() {
    ESP_ERROR_CHECK(esp_task_wdt_add(nullptr));
    uint64_t due_ms = uptime_ms();
    for (;;) {
        wait_until(due_ms);
        last_sample_ms_ = due_ms;
        sample();
        publish_snapshot();
        on_stored_();

        // A fixed grid, so that the time spent on a sample does not add up. If
        // whole slots were missed, they are skipped and counted.
        const uint64_t interval_ms = monitor_.config().interval_s * 1000ull;
        due_ms += interval_ms;
        const uint64_t now_ms = uptime_ms();
        if (due_ms + interval_ms <= now_ms) {
            const uint64_t missed = (now_ms - due_ms) / interval_ms;
            missed_samples_ += static_cast<uint32_t>(missed);
            due_ms += missed * interval_ms;
        }
    }
}

void Sampler::wait_until(uint64_t& due_ms) {
    for (;;) {
        esp_task_wdt_reset();
        const uint64_t now_ms = uptime_ms();
        if (now_ms >= due_ms) return;
        Command command;
        const uint64_t slice_ms = std::min(due_ms - now_ms, kWatchdogSliceMs);
        if (xQueueReceive(queue_, &command, pdMS_TO_TICKS(slice_ms)) != pdTRUE) continue;
        switch (command.kind) {
            case Command::Kind::kConfig:
                monitor_.set_config(command.config, uptime_ms());
                on_stored_();
                due_ms = std::max(uptime_ms(), last_sample_ms_ + command.config.interval_s * 1000ull);
                break;
            case Command::Kind::kTime:
                monitor_.on_time_sync(command.up_ms, command.epoch_ms);
                publish_snapshot();
                on_stored_();
                break;
        }
    }
}

void Sampler::sample() {
    const uint64_t at_ms = uptime_ms();
    csm::SensorResult result{sensor_.start_conversion(), 0};
    if (result.status == csm::SensorStatus::kOk) {
        // The first tick may be almost over already, hence one more.
        vTaskDelay(pdMS_TO_TICKS(csm::Ds18b20::kConversionMs) + 1);
        result = sensor_.read_temperature();
    }
    if (!monitor_.on_sample(result, at_ms)) ESP_LOGE(kTag, "reading not stored: flash refused the write");
}

void Sampler::publish_snapshot() {
    std::lock_guard guard(snapshot_lock_);
    snapshot_.last = monitor_.last_reading();
    snapshot_.has_reading = monitor_.has_reading();
    snapshot_.alerts = monitor_.alerts();
    snapshot_.unsaved = monitor_.unsaved_records();
    snapshot_.missed_samples = missed_samples_;
    snapshot_.clock_epoch_s = monitor_.epoch_s(uptime_ms());
}

SamplerSnapshot Sampler::snapshot() {
    std::lock_guard guard(snapshot_lock_);
    return snapshot_;
}
