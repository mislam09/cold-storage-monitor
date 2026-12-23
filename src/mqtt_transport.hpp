#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "coldcore/config.hpp"
#include "coldcore/uplink.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "mqtt_client.h"
#include "settings.hpp"

struct TransportEvent {
    enum class Kind : uint8_t { kConnected, kClosed, kAck, kWake } kind;
    uint32_t session;
    int token;
};

using ConfigText = char[csm::kConfigTextMax];

// MQTT 3.1.1 through esp-mqtt. The library's own reconnect and resend logic is
// switched off: the flash log decides what is sent again, and Uplink decides
// when. Each session is one start/stop of the client, and stopping it empties
// the library's outbox.
class MqttTransport final : public csm::Transport {
public:
    static constexpr UBaseType_t kEventQueueLength = 16;
    static constexpr UBaseType_t kResendQueueLength = 2;  // one per stream
    static constexpr int kStackBytes = 6144;
    static constexpr int kPriority = 6;

    void init(Settings& settings, const char* device_id, bool simulated);
    bool configured() const { return client_ != nullptr; }

    bool open() override;
    void close() override;
    int publish(csm::Stream stream, const char* payload, size_t len) override;
    void publish_unreadable(const char* payload, size_t len) override;

    // Retained. Not tracked: the next status replaces it.
    void publish_status(const char* payload, size_t len);
    void publish_config_state(const char* payload, size_t len);
    void announce_online();

    // Waits for an event of the current session. Returns false on a timeout or a
    // wake-up.
    bool wait_event(TransportEvent& event, TickType_t ticks);
    // Fetches the newest configuration text received, if any.
    bool take_config(ConfigText& text);
    // Fetches the next request to send records again, if any.
    bool take_resend(csm::ResendRequest& request);
    // Ends a wait_event() early. Does nothing if the queue is full, because then
    // the waiter is busy already.
    void wake();

    // Smallest free stack of the client task so far, in bytes; 0 before the first
    // session. Measured by the task itself, because its handle dies with every
    // session.
    uint32_t client_stack_free() const { return client_stack_free_; }
    uint32_t lost_events() const { return lost_events_; }

private:
    static constexpr size_t kTopicMax = 64;

    static void on_event(void* self, esp_event_base_t base, int32_t id, void* data);
    void post(TransportEvent::Kind kind, int token = 0);
    void on_message(const esp_mqtt_event_t& event);

    esp_mqtt_client_handle_t client_ = nullptr;
    bool started_ = false;
    std::atomic<uint32_t> session_{0};
    std::atomic<uint32_t> lost_events_{0};
    std::atomic<uint32_t> client_stack_free_{0};

    StaticQueue_t events_control_;
    uint8_t events_storage_[kEventQueueLength * sizeof(TransportEvent)];
    QueueHandle_t events_ = nullptr;
    StaticQueue_t config_control_;
    uint8_t config_storage_[sizeof(ConfigText)];
    QueueHandle_t config_ = nullptr;

    StaticQueue_t resend_control_;
    uint8_t resend_storage_[kResendQueueLength * sizeof(csm::ResendRequest)];
    QueueHandle_t resend_ = nullptr;

    char topic_reading_[kTopicMax];
    char topic_event_[kTopicMax];
    char topic_unreadable_[kTopicMax];
    char topic_status_[kTopicMax];
    char topic_online_[kTopicMax];
    char topic_config_set_[kTopicMax];
    char topic_config_state_[kTopicMax];
    char topic_resend_[kTopicMax];
};
