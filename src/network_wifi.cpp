#include <atomic>
#include <cstring>

#include "coldcore/backoff.hpp"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "network.hpp"

namespace {

constexpr char kTag[] = "wifi";
constexpr uint64_t kAssociationTimeoutMs = 20000;

class HardwareRandom final : public csm::Random {
public:
    uint32_t next() override { return esp_random(); }
};

std::atomic<bool> s_up{false};
std::atomic<bool> s_connecting{false};
bool s_configured = false;
uint64_t s_attempt_at_ms = 0;
uint64_t s_next_attempt_ms = 0;
csm::Backoff s_backoff{1000, 60000};
HardwareRandom s_random;

void on_event(void*, esp_event_base_t base, int32_t id, void* data) {
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        s_up = true;
        s_connecting = false;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(kTag, "disconnected, reason %d",
                 static_cast<const wifi_event_sta_disconnected_t*>(data)->reason);
        s_up = false;
        s_connecting = false;
    }
}

}  // namespace

void network_start(Settings& settings) {
    char ssid[Settings::kTextMax];
    char password[Settings::kTextMax];
    if (!settings.get("wifi_ssid", ssid)) {
        ESP_LOGW(kTag, "no network configured, use: wifi <ssid> <password>");
        return;
    }
    settings.get("wifi_pass", password);

    esp_netif_create_default_wifi_sta();
    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_event, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, nullptr));

    wifi_config_t config{};
    // Both fields may use their full length without a terminator.
    std::strncpy(reinterpret_cast<char*>(config.sta.ssid), ssid, sizeof config.sta.ssid);
    std::strncpy(reinterpret_cast<char*>(config.sta.password), password, sizeof config.sta.password);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
    ESP_ERROR_CHECK(esp_wifi_start());
    s_configured = true;
}

bool network_up() { return s_up; }

void network_tick(uint64_t now_ms) {
    if (!s_configured) return;
    if (s_up) {
        s_backoff.reset();
        s_next_attempt_ms = 0;
        return;
    }
    if (s_connecting) {
        if (now_ms - s_attempt_at_ms < kAssociationTimeoutMs) return;
        esp_wifi_disconnect();
        s_connecting = false;
    }
    if (s_next_attempt_ms == 0) s_next_attempt_ms = now_ms + s_backoff.next_delay_ms(s_random);
    if (now_ms < s_next_attempt_ms) return;
    s_next_attempt_ms = 0;
    s_attempt_at_ms = now_ms;
    s_connecting = true;
    if (esp_wifi_connect() != ESP_OK) s_connecting = false;
}
