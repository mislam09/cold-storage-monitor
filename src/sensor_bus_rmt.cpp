#include "esp_log.h"
#include "onewire_bus.h"
#include "sdkconfig.h"
#include "sensor_bus.hpp"

namespace {

// The RMT peripheral generates and samples the 1-Wire time slots in hardware,
// so Wi-Fi interrupts cannot stretch them.
class RmtOneWireBus final : public csm::OneWireBus {
public:
    RmtOneWireBus() {
        onewire_bus_config_t bus{};
        bus.bus_gpio_num = CONFIG_CSM_ONEWIRE_GPIO;
        const onewire_bus_rmt_config_t rmt{.max_rx_bytes = 10};
        const esp_err_t err = onewire_new_bus_rmt(&bus, &rmt, &bus_);
        if (err != ESP_OK) {
            bus_ = nullptr;
            ESP_LOGE("onewire", "bus not available: %s", esp_err_to_name(err));
        }
    }

    bool reset() override { return bus_ != nullptr && onewire_bus_reset(bus_) == ESP_OK; }

    bool write(const uint8_t* data, size_t len) override {
        return onewire_bus_write_bytes(bus_, data, static_cast<uint8_t>(len)) == ESP_OK;
    }

    bool read(uint8_t* data, size_t len) override {
        return onewire_bus_read_bytes(bus_, data, len) == ESP_OK;
    }

private:
    onewire_bus_handle_t bus_ = nullptr;
};

}  // namespace

csm::OneWireBus& sensor_bus() {
    static RmtOneWireBus bus;
    return bus;
}

const char* handle_simulation_command(std::string_view) { return nullptr; }
