#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "onewire_bus.h"
#include "sdkconfig.h"
#include "sensor_bus.hpp"

namespace {

constexpr auto kPin = static_cast<gpio_num_t>(CONFIG_CSM_ONEWIRE_GPIO);

// 1-Wire time slots made by UART1: one UART byte per bit, with transmitter and
// receiver on the same open-drain pin. The timing comes from the UART hardware,
// so interrupts cannot stretch a slot.
//
// The component also has an RMT backend. In version 1.1.2 that one leaves its
// receiver armed if the line never moves, and every later reset fails until the
// device restarts. A brief short to ground would cost the sensor.
class UartOneWireBus final : public csm::OneWireBus {
public:
    UartOneWireBus() {
        onewire_bus_config_t bus{};
        bus.bus_gpio_num = kPin;
        // Keeps the line defined if the cable with the 4.7 kOhm resistor comes off.
        bus.flags.en_pull_up = true;
        const onewire_bus_uart_config_t uart{.uart_port_num = UART_NUM_1};
        const esp_err_t err = onewire_new_bus_uart(&bus, &uart, &bus_);
        if (err != ESP_OK) {
            bus_ = nullptr;
            ESP_LOGE("onewire", "bus not available: %s", esp_err_to_name(err));
        }
    }

    Reset reset() override {
        if (bus_ == nullptr) return Reset::kSilence;
        const esp_err_t err = onewire_bus_reset(bus_);
        if (err == ESP_OK) return Reset::kPresence;
        if (err == ESP_ERR_NOT_FOUND) return Reset::kSilence;
        // Not even the echo of the reset pulse came back.
        return gpio_get_level(kPin) == 0 ? Reset::kLineLow : Reset::kSilence;
    }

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
    static UartOneWireBus bus;
    return bus;
}

const char* handle_simulation_command(std::string_view) { return nullptr; }
