#include "coldcore/ds18b20.hpp"

#include <algorithm>
#include <array>

#include "coldcore/crc.hpp"

namespace csm {
namespace {

constexpr uint8_t kSkipRom = 0xCC;
constexpr uint8_t kConvertT = 0x44;
constexpr uint8_t kReadScratchpad = 0xBE;

SensorResult decode(const std::array<uint8_t, 9>& pad) {
    const auto all = [&pad](uint8_t v) {
        return std::all_of(pad.begin(), pad.end(), [v](uint8_t b) { return b == v; });
    };
    // Nine zero bytes have a valid CRC, so a shorted data line has to be
    // recognised before the CRC is looked at. It would read as 0.0 C.
    if (all(0x00)) return {SensorStatus::kBusShorted, 0};
    if (all(0xFF)) return {SensorStatus::kNoDevice, 0};
    if (crc8_maxim(pad.data(), 8) != pad[8]) return {SensorStatus::kCrcMismatch, 0};

    // Below 12 bit resolution the low bits are undefined.
    const int undefined_bits = 3 - ((pad[4] >> 5) & 0x3);
    int16_t raw = static_cast<int16_t>(pad[0] | (pad[1] << 8));
    raw = static_cast<int16_t>(raw & ~((1 << undefined_bits) - 1));
    return {SensorStatus::kOk, raw * 125 / 2};
}

}  // namespace

bool Ds18b20::start_conversion() {
    const uint8_t command[] = {kSkipRom, kConvertT};
    return bus_.reset() && bus_.write(command, sizeof command);
}

SensorResult Ds18b20::read_temperature() {
    SensorResult result;
    for (int attempt = 0; attempt < kReadAttempts; ++attempt) {
        const uint8_t command[] = {kSkipRom, kReadScratchpad};
        std::array<uint8_t, 9> pad{};
        if (!bus_.reset() || !bus_.write(command, sizeof command) ||
            !bus_.read(pad.data(), pad.size())) {
            result = {SensorStatus::kNoDevice, 0};
            continue;
        }
        result = decode(pad);
        if (result.status == SensorStatus::kOk) break;
    }
    return result;
}

}  // namespace csm
