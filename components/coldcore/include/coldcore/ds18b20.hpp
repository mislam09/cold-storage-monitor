#pragma once

#include <cstddef>
#include <cstdint>

#include "coldcore/record.hpp"

namespace csm {

class OneWireBus {
public:
    enum class Reset : uint8_t {
        kPresence,  // a device answered
        kSilence,   // the line works, nobody answered
        kLineLow,   // the line does not come up: shorted, or no pull-up
    };

    virtual ~OneWireBus() = default;
    virtual Reset reset() = 0;
    // Returns false if the line did not follow, for example because it is held low.
    virtual bool write(const uint8_t* data, size_t len) = 0;
    // Returns false if the time slots could not be generated.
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

    // Returns kOk if the conversion is running.
    SensorStatus start_conversion();
    SensorResult read_temperature();

private:
    SensorStatus select(uint8_t command);

    OneWireBus& bus_;
};

}  // namespace csm
