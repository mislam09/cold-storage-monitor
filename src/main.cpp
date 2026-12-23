#include <cstdio>

#include "coldcore/backoff.hpp"
#include "coldcore/monitor.hpp"
#include "coldcore/uplink.hpp"
#include "comms_task.hpp"
#include "config_service.hpp"
#include "console_task.hpp"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "mqtt_transport.hpp"
#include "network.hpp"
#include "partition_flash.hpp"
#include "rtos.hpp"
#include "sampler_task.hpp"
#include "sensor_bus.hpp"
#include "settings.hpp"
#include "status.hpp"

namespace {

constexpr char kTag[] = "main";

#ifdef CONFIG_CSM_SIMULATION
constexpr bool kSimulated = true;
#else
constexpr bool kSimulated = false;
#endif

class HardwareRandom final : public csm::Random {
public:
    uint32_t next() override { return esp_random(); }
};

// All long-lived objects, including both record logs and every task stack, are
// static. After start-up only lwIP, Wi-Fi and the MQTT client use the heap.
RtosLock s_readings_lock;
RtosLock s_events_lock;
csm::FlashLog::Sector s_readings_table[256];
csm::FlashLog::Sector s_events_table[16];
csm::FlashLog s_readings(s_readings_lock, sizeof(csm::ReadingBytes), s_readings_table);
csm::FlashLog s_events(s_events_lock, sizeof(csm::EventBytes), s_events_table);
csm::Monitor s_monitor(s_readings, s_events);
Settings s_settings;
HardwareRandom s_random;
MqttTransport s_transport;
csm::Uplink s_uplink(s_transport, s_events, s_readings, s_random);
char s_device_id[16];

void mount(csm::FlashLog& log, PartitionFlash& flash, const char* name) {
    const uint64_t start_ms = uptime_ms();
    if (!log.mount(flash, esp_random())) {
        // Sampling and alert evaluation still run; the status shows the
        // records that could not be stored.
        ESP_LOGE(kTag, "%s: partition missing or wrong size", name);
        return;
    }
    const csm::FlashLog::Stats s = log.stats();
    ESP_LOGI(kTag, "%s: next %u, %u waiting, %u damaged slots, room for %u, mounted in %u ms", name,
             static_cast<unsigned>(s.next_seq), static_cast<unsigned>(s.pending),
             static_cast<unsigned>(s.damaged), static_cast<unsigned>(s.capacity),
             static_cast<unsigned>(uptime_ms() - start_ms));
}

Sampler* s_sampler_for_sntp = nullptr;

esp_err_t start_sntp(Sampler& sampler) {
    static char server[Settings::kTextMax];
    if (!s_settings.get("ntp", server)) std::snprintf(server, sizeof server, "pool.ntp.org");
    s_sampler_for_sntp = &sampler;
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(server);
    config.sync_cb = [](timeval* tv) {
        s_sampler_for_sntp->post_time(uptime_ms(), tv->tv_sec * 1000ll + tv->tv_usec / 1000);
    };
    return esp_netif_sntp_init(&config);
}

// Can be repeated after an error.
esp_err_t try_network(Sampler& sampler) {
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK) return err;
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;  // the latter: it exists
    err = network_start(s_settings);
    return err == ESP_OK ? start_sntp(sampler) : err;
}

// Starting the network is what is most likely to crash: Wi-Fi draws the highest
// current, and its driver aborts on some errors. A device that crashed three times
// in a row therefore measures for a while before it tries again. Should it crash
// even without the network, that was not the cause, and the next start has it again.
constexpr uint32_t kCrashesBeforePause = 3;
constexpr uint32_t kPauseMs = 10 * 60 * 1000;
constexpr uint32_t kStableMs = 60 * 1000;

void start_network(Sampler& sampler, uint32_t crashes) {
    if (crashes % (kCrashesBeforePause + 1) == kCrashesBeforePause) {
        ESP_LOGE(kTag, "%u crashes in a row, network starts in %u s", static_cast<unsigned>(crashes),
                 static_cast<unsigned>(kPauseMs / 1000));
        vTaskDelay(pdMS_TO_TICKS(kPauseMs));
    }
    csm::Backoff backoff{1000, 60000};
    for (;;) {
        const esp_err_t err = try_network(sampler);
        if (err == ESP_OK) break;
        ESP_LOGE(kTag, "network not started: %s", esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(backoff.next_delay_ms(s_random)));
    }
    if (crashes == 0) return;
    vTaskDelay(pdMS_TO_TICKS(kStableMs));
    s_settings.forget_crashes();
}

}  // namespace

extern "C" void app_main() {
    s_settings.open();
    static PartitionFlash readings_flash("readings");
    static PartitionFlash events_flash("events");
    mount(s_readings, readings_flash, "readings");
    mount(s_events, events_flash, "events");

    const uint32_t boot = s_settings.next_boot(csm::Monitor::newest_boot(s_readings, s_events));
    static Sampler sampler(s_monitor, sensor_bus());
    static ConfigService config(s_settings, sampler);
    config.load();
    const uint32_t replayed = s_monitor.start({boot, kSimulated}, config.current());
    ESP_LOGI(kTag, "boot %u, %u stored readings evaluated again", static_cast<unsigned>(boot),
             static_cast<unsigned>(replayed));

    const uint32_t crashes = s_settings.count_crashes(reset_was_crash());
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_efuse_mac_get_default(mac));
    std::snprintf(s_device_id, sizeof s_device_id, "csm-%02x%02x%02x", mac[3], mac[4], mac[5]);

    static const StatusSources sources{s_device_id, boot, crashes, kSimulated, s_settings.was_reset(),
                                       sampler, s_readings, s_events, s_uplink};
    s_transport.init(s_settings, s_device_id, kSimulated);
    static CommsTask comms(s_uplink, s_transport, config, sources);

    // The network comes last. Whatever is wrong with it, readings are being stored
    // and the console can be used to correct the settings.
    sampler.start([] { s_transport.wake(); });
    comms.start();
    static ConsoleTask console(s_settings, config, comms);
    comms.set_console_task(console.start());
    start_network(sampler, crashes);
}
