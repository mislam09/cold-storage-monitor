#pragma once

#include <cstddef>
#include <cstdint>

#include "coldcore/record.hpp"

namespace csm {

class OneWireBus {
public:
    virtual ~OneWireBus() = default;
    // Sends a reset pulse. Returns true if a device answered with a presence pulse.
    virtual bool reset() = 0;
    virtual bool write(const uint8_t* data, size_t len) = 0;
    virtual bool read(uint8_t* data, size_t len) = 0;
};

struct SensorResult {
    SensorStatus status = SensorStatus::kNoDevice;
    MilliC temp = 0;
};

// One DS18B20, externally powered, alone on its bus (it is addressed with SKIP
// ROM). Conversion and read-out are separate calls so that the caller decides
// how to wait for the conversion.
class Ds18b20 {
public:
    static constexpr uint32_t kConversionMs = 750;  // 12 bit, datasheet maximum
    static constexpr int kReadAttempts = 3;

    explicit Ds18b20(OneWireBus& bus) : bus_(bus) {}

    bool start_conversion();
    SensorResult read_temperature();

private:
    OneWireBus& bus_;
};

}  // namespace csm
