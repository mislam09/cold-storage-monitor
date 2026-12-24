#include "comms_task.hpp"

#include "coldcore/json.hpp"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "network.hpp"

namespace {
constexpr char kTag[] = "comms";
}

TaskHandle_t CommsTask::start() {
    task_ = storage_.start([](void* self) { static_cast<CommsTask*>(self)->run(); }, "comms", this,
                           kPriority, kCore);
    return task_;
}

void CommsTask::run() {
    ESP_ERROR_CHECK(esp_task_wdt_add(nullptr));
    uint64_t next_status_ms = 0;
    for (;;) {
        esp_task_wdt_reset();
        TransportEvent event;
        const bool received = transport_.wait_event(event, pdMS_TO_TICKS(250));
        const uint64_t now_ms = uptime_ms();
        if (received) {
            switch (event.kind) {
                case TransportEvent::Kind::kConnected:
                    uplink_.on_connected(now_ms);
                    transport_.announce_online();
                    publish_config_state(nullptr);
                    next_status_ms = now_ms;
                    ESP_LOGI(kTag, "connected, %u readings waiting",
                             static_cast<unsigned>(sources_.readings.stats().pending));
                    break;
                case TransportEvent::Kind::kClosed:
                    ESP_LOGW(kTag, "connection closed");
                    uplink_.on_closed(now_ms);
                    break;
                case TransportEvent::Kind::kAck:
                    uplink_.on_ack(event.token);
                    break;
                case TransportEvent::Kind::kWake:
                    break;
            }
        }
        handle_config();
        csm::ResendRequest request;
        while (transport_.take_resend(request)) uplink_.resend(request);
        network_tick(now_ms);
        uplink_.tick(now_ms, network_up() && transport_.configured());
        if (uplink_.online() && now_ms >= next_status_ms) {
            next_status_ms = now_ms + kStatusPeriodMs;
            const size_t len = status(buffer_, sizeof buffer_);
            transport_.publish_status(buffer_, len);
        }
    }
}

size_t CommsTask::status(char* out, size_t size) {
    return encode_status(sources_, {task_, console_, transport_.client_stack_free()}, transport_.lost_events(),
                         out, size);
}

void CommsTask::handle_config() {
    if (config_changed_.exchange(false)) publish_config_state(nullptr);
    ConfigText text;
    if (!transport_.take_config(text)) return;
    char error[96];
    const bool ok = config_.apply(text, error, sizeof error);
    if (!ok) ESP_LOGW(kTag, "configuration rejected: %s", error);
    publish_config_state(ok ? nullptr : error);
}

void CommsTask::publish_config_state(const char* error) {
    if (!uplink_.online()) return;
    ConfigText active;
    csm::format_config(config_.current(), active, sizeof active);
    csm::JsonWriter json(buffer_, sizeof buffer_);
    json.begin().text("active", active);
    if (error != nullptr) json.text("rejected", error);
    json.end();
    transport_.publish_config_state(buffer_, json.length());
}
