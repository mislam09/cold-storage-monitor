#include "status.hpp"

#include <algorithm>

#include "coldcore/json.hpp"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_system.h"

namespace {

const char* reset_reason() {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON: return "power_on";
        case ESP_RST_SW: return "software";
        case ESP_RST_PANIC: return "panic";
        case ESP_RST_INT_WDT: return "interrupt_watchdog";
        case ESP_RST_TASK_WDT: return "task_watchdog";
        case ESP_RST_WDT: return "other_watchdog";
        case ESP_RST_BROWNOUT: return "brownout";
        case ESP_RST_EXT: return "external";
        default: return "unknown";
    }
}

void write_log(csm::JsonWriter& json, const char* key, csm::FlashLog& log) {
    const csm::FlashLog::Stats s = log.stats();
    uint8_t payload[csm::FlashLog::kMaxPayload];
    const uint32_t undelivered = log.next_pending(0, payload);
    json.begin(key)
        .hex("log", s.log_id)
        .number("oldest_seq", s.oldest_seq)
        .number("next_seq", s.next_seq)
        // Below this number everything has been acknowledged by the broker.
        .number("undelivered_from", undelivered == 0 ? s.next_seq : std::min(undelivered, s.next_seq))
        .number("pending", s.pending)
        .number("capacity", s.capacity)
        .number("overwritten", s.overwritten)
        .number("damaged", s.damaged)
        .number("io_failures", s.io_failures)
        .number("max_erases", s.max_erase_count)
        .end();
}

void write_stack(csm::JsonWriter& json, const char* key, TaskHandle_t task) {
    json.number(key, uxTaskGetStackHighWaterMark(task));
}

}  // namespace

bool reset_was_crash() {
    switch (esp_reset_reason()) {
        case ESP_RST_PANIC:
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:
        case ESP_RST_BROWNOUT: return true;
        default: return false;
    }
}

size_t encode_status(const StatusSources& src, const TaskStacks& stacks, uint32_t lost_events,
                     char* out, size_t size) {
    const SamplerSnapshot s = src.sampler.snapshot();
    csm::JsonWriter json(out, size);
    json.begin()
        .text("device", src.device_id)
        .text("version", esp_app_get_description()->version)
        .number("boot", src.boot)
        .text("reset", reset_reason())
        .number("crashes", src.crashes)
        .number("up_ms", static_cast<int64_t>(uptime_ms()));
    if (s.clock_epoch_s != 0) json.number("ts", s.clock_epoch_s);
    if (src.simulated) json.flag("sim", true);
    if (src.settings_reset) json.flag("settings_reset", true);

    if (s.has_reading) {
        if (s.last.status == csm::SensorStatus::kOk) {
            json.temperature("temp_c", s.last.temp);
        } else {
            json.text("fault", csm::to_string(s.last.status));
        }
    }
    json.array("active");
    for (size_t i = 0; i < csm::kConditions; ++i) {
        const auto c = static_cast<csm::Condition>(i);
        if (s.alerts.active(c)) json.text(nullptr, csm::to_string(c));
    }
    json.end_array();
    json.number("unsaved_records", s.unsaved).number("missed_samples", s.missed_samples);

    write_log(json, "readings", src.readings);
    write_log(json, "events", src.events);

    const csm::Uplink::Counters& c = src.uplink.counters();
    json.begin("uplink")
        .number("sessions", c.sessions)
        .number("published", c.published)
        .number("acknowledged", c.acknowledged)
        .number("ack_timeouts", c.ack_timeouts)
        .number("lost_events", lost_events)
        .end();

    json.begin("stack_free");
    write_stack(json, "sampler", src.sampler.task());
    write_stack(json, "comms", stacks.comms);
    write_stack(json, "console", stacks.console);
    json.number("mqtt", stacks.mqtt_free);
    json.end();
    json.number("heap_free", static_cast<int64_t>(esp_get_free_heap_size()));
    json.number("heap_min_free", static_cast<int64_t>(esp_get_minimum_free_heap_size()));
    json.end();
    return json.length();
}
