#include <cstdlib>
#include <mutex>

#include "coldsim/ds18b20_model.hpp"
#include "nvs.h"
#include "rtos.hpp"
#include "sensor_bus.hpp"

namespace {

using Fault = csm::sim::Ds18b20Model::Fault;

// The model behind a lock, because the console task changes what the sampler
// reads.
class SimulatedBus final : public csm::OneWireBus {
public:
    bool reset() override {
        while (hang_) vTaskDelay(portMAX_DELAY);
        std::lock_guard guard(lock_);
        if (!loaded_) load();
        // One LSB of ripple, as a real sensor shows. A constant value would
        // trip the stuck-sensor check.
        ripple_ = !ripple_;
        model_.set_temperature(target_ + (ripple_ ? 63 : 0));
        return model_.reset();
    }
    bool write(const uint8_t* data, size_t len) override {
        std::lock_guard guard(lock_);
        return model_.write(data, len);
    }
    bool read(uint8_t* data, size_t len) override {
        std::lock_guard guard(lock_);
        return model_.read(data, len);
    }

    // Saved, because a compartment does not cool down when the device restarts.
    void set_temperature(csm::MilliC temp) {
        std::lock_guard guard(lock_);
        target_ = temp;
        loaded_ = true;
        nvs_handle_t nvs;
        if (nvs_open("sim", NVS_READWRITE, &nvs) != ESP_OK) return;
        nvs_set_i32(nvs, "temp", temp);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    void set_fault(Fault fault) {
        std::lock_guard guard(lock_);
        model_.set_fault(fault);
    }
    void power_on() {
        std::lock_guard guard(lock_);
        model_.power_on(1);
    }
    void hang() { hang_ = true; }

private:
    void load() {
        loaded_ = true;
        nvs_handle_t nvs;
        if (nvs_open("sim", NVS_READONLY, &nvs) != ESP_OK) return;
        nvs_get_i32(nvs, "temp", &target_);
        nvs_close(nvs);
    }

    RtosLock lock_;
    bool loaded_ = false;
    csm::sim::Ds18b20Model model_;
    csm::MilliC target_ = 4000;
    bool ripple_ = false;
    volatile bool hang_ = false;
};

SimulatedBus& simulated_bus() {
    static SimulatedBus bus;
    return bus;
}

}  // namespace

csm::OneWireBus& sensor_bus() { return simulated_bus(); }

const char* handle_simulation_command(std::string_view arguments) {
    SimulatedBus& bus = simulated_bus();
    if (arguments.starts_with("temp ")) {
        char* end = nullptr;
        const double celsius = std::strtod(arguments.data() + 5, &end);
        if (end == arguments.data() + 5 || celsius < -55 || celsius > 125) return "usage: sim temp <-55..125>";
        bus.set_temperature(static_cast<csm::MilliC>(celsius * 1000));
        return "ok";
    }
    constexpr struct {
        std::string_view name;
        Fault fault;
    } kFaults[] = {
        {"fault none", Fault::kNone},     {"fault open", Fault::kDisconnected},
        {"fault short", Fault::kShorted}, {"fault noise", Fault::kNoisy},
        {"fault frozen", Fault::kFrozen},
    };
    for (const auto& f : kFaults) {
        if (arguments == f.name) {
            bus.set_fault(f.fault);
            return "ok";
        }
    }
    if (arguments == "brownout") {
        bus.power_on();
        return "ok";
    }
    if (arguments == "hang") {
        bus.hang();
        return "ok";
    }
    return "usage: sim temp <c> | sim fault none|open|short|noise|frozen | sim brownout | sim hang";
}
