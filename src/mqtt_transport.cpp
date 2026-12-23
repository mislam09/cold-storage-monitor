#include "mqtt_transport.hpp"

#include <cstdio>
#include <cstring>
#include <string_view>

#include "esp_log.h"

namespace {
constexpr char kTag[] = "mqtt";
constexpr int kNetworkTimeoutMs = 10000;
// Longer than Uplink::kAckTimeoutMs, so the library never resends on a live
// connection. MQTT 3.1.1 forbids that, and the log resends anyway.
constexpr int kLibraryResendMs = 60000;
}  // namespace

void MqttTransport::init(Settings& settings, const char* device_id, bool simulated) {
    events_ = xQueueCreateStatic(kEventQueueLength, sizeof(TransportEvent), events_storage_, &events_control_);
    config_ = xQueueCreateStatic(1, sizeof(ConfigText), config_storage_, &config_control_);
    resend_ = xQueueCreateStatic(kResendQueueLength, sizeof(csm::ResendRequest), resend_storage_, &resend_control_);

    std::snprintf(topic_reading_, kTopicMax, "csm/%s/reading", device_id);
    std::snprintf(topic_event_, kTopicMax, "csm/%s/event", device_id);
    std::snprintf(topic_unreadable_, kTopicMax, "csm/%s/unreadable", device_id);
    std::snprintf(topic_status_, kTopicMax, "csm/%s/status", device_id);
    std::snprintf(topic_online_, kTopicMax, "csm/%s/online", device_id);
    std::snprintf(topic_config_set_, kTopicMax, "csm/%s/config/set", device_id);
    std::snprintf(topic_config_state_, kTopicMax, "csm/%s/config/state", device_id);
    std::snprintf(topic_resend_, kTopicMax, "csm/%s/resend", device_id);

    char uri[Settings::kTextMax];
    if (!settings.get("broker", uri)) {
        ESP_LOGW(kTag, "no broker configured, use: broker mqtt://<host>:<port>");
        return;
    }

    esp_mqtt_client_config_t config{};
    config.broker.address.uri = uri;
    config.credentials.client_id = device_id;
    config.session.last_will.topic = topic_online_;
    config.session.last_will.msg = "0";
    config.session.last_will.qos = 1;
    config.session.last_will.retain = 1;
    config.session.keepalive = 30;
    config.session.message_retransmit_timeout = kLibraryResendMs;
    config.network.disable_auto_reconnect = true;
    config.network.timeout_ms = kNetworkTimeoutMs;
    config.task.priority = kPriority;
    config.task.stack_size = kStackBytes;
    config.buffer.size = 1024;
    config.buffer.out_size = 2048;
    client_ = esp_mqtt_client_init(&config);
    if (client_ == nullptr) {
        ESP_LOGE(kTag, "broker address rejected: %s", uri);
        return;
    }
    esp_mqtt_client_register_event(client_, MQTT_EVENT_ANY, on_event, this);
    ESP_LOGI(kTag, "device %s%s", device_id, simulated ? " (simulated sensor)" : "");
}

bool MqttTransport::open() {
    if (client_ == nullptr) return false;
    ++session_;
    started_ = esp_mqtt_client_start(client_) == ESP_OK;
    return started_;
}

void MqttTransport::close() {
    if (!started_) return;
    // Returns after the client task has ended, so no event of this session can
    // be posted afterwards.
    esp_mqtt_client_stop(client_);
    started_ = false;
}

int MqttTransport::publish(csm::Stream stream, const char* payload, size_t len) {
    const char* topic = stream == csm::Stream::kEvent ? topic_event_ : topic_reading_;
    return esp_mqtt_client_publish(client_, topic, payload, static_cast<int>(len), 1, 0);
}

void MqttTransport::publish_unreadable(const char* payload, size_t len) {
    esp_mqtt_client_publish(client_, topic_unreadable_, payload, static_cast<int>(len), 0, 0);
}

void MqttTransport::publish_status(const char* payload, size_t len) {
    esp_mqtt_client_publish(client_, topic_status_, payload, static_cast<int>(len), 0, 1);
}

void MqttTransport::publish_config_state(const char* payload, size_t len) {
    esp_mqtt_client_publish(client_, topic_config_state_, payload, static_cast<int>(len), 0, 1);
}

void MqttTransport::announce_online() {
    esp_mqtt_client_publish(client_, topic_online_, "1", 1, 0, 1);
    esp_mqtt_client_subscribe_single(client_, topic_config_set_, 1);
    esp_mqtt_client_subscribe_single(client_, topic_resend_, 1);
}

void MqttTransport::post(TransportEvent::Kind kind, int token) {
    const TransportEvent event{kind, session_, token};
    // If the comms task does not keep up, the event is dropped. A lost
    // acknowledgement or disconnect shows up as an acknowledgement timeout,
    // which rebuilds the session and sends the records again.
    if (xQueueSend(events_, &event, pdMS_TO_TICKS(100)) != pdTRUE) ++lost_events_;
}

void MqttTransport::on_event(void* self, esp_event_base_t, int32_t id, void* data) {
    auto& transport = *static_cast<MqttTransport*>(self);
    const auto& event = *static_cast<esp_mqtt_event_t*>(data);
    transport.client_stack_free_ = uxTaskGetStackHighWaterMark(nullptr);
    switch (static_cast<esp_mqtt_event_id_t>(id)) {
        case MQTT_EVENT_CONNECTED:
            transport.post(TransportEvent::Kind::kConnected);
            break;
        case MQTT_EVENT_DISCONNECTED:
            transport.post(TransportEvent::Kind::kClosed);
            break;
        case MQTT_EVENT_PUBLISHED:
            transport.post(TransportEvent::Kind::kAck, event.msg_id);
            break;
        case MQTT_EVENT_DATA:
            transport.on_message(event);
            break;
        default:
            break;
    }
}

void MqttTransport::on_message(const esp_mqtt_event_t& event) {
    ConfigText text{};
    const bool whole = event.current_data_offset == 0 && event.data_len == event.total_data_len;
    if (!whole || event.data_len >= static_cast<int>(sizeof text)) {
        ESP_LOGW(kTag, "message ignored: too long");
        return;
    }
    std::memcpy(text, event.data, static_cast<size_t>(event.data_len));
    const std::string_view topic(event.topic, static_cast<size_t>(event.topic_len));
    if (topic == topic_config_set_) {
        // One place: a newer command replaces one that was not read yet.
        xQueueOverwrite(config_, &text);
    } else {
        csm::ResendRequest request;
        // If the queue is full the request is dropped. The receiver repeats it.
        if (csm::parse_resend(text, request)) xQueueSend(resend_, &request, 0);
    }
    wake();
}

void MqttTransport::wake() {
    const TransportEvent event{TransportEvent::Kind::kWake, session_, 0};
    xQueueSend(events_, &event, 0);
}

bool MqttTransport::wait_event(TransportEvent& event, TickType_t ticks) {
    if (xQueueReceive(events_, &event, ticks) != pdTRUE) return false;
    return event.kind != TransportEvent::Kind::kWake && event.session == session_;
}

bool MqttTransport::take_resend(csm::ResendRequest& request) {
    return xQueueReceive(resend_, &request, 0) == pdTRUE;
}

bool MqttTransport::take_config(ConfigText& text) { return xQueueReceive(config_, &text, 0) == pdTRUE; }
