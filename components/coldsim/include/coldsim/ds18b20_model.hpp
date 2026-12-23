#pragma once

#include <array>
#include <cstdint>

#include "coldcore/ds18b20.hpp"

namespace csm::sim {

// A DS18B20 at the level of bytes on the wire, so that the production protocol
// code runs unchanged against it. Used by the host tests and by the simulation
// firmware. Never linked into the production firmware.
class Ds18b20Model final : public OneWireBus {
public:
    enum class Fault : uint8_t {
        kNone,
        kDisconnected,
        kShorted,           // the line is low from the start
        kShortedInWrite,    // the line goes low once the device has answered
        kShortedInRead,     // the line goes low after the command
        kNoisy,
        kFrozen,
    };

    Ds18b20Model() { power_on(); }

    void set_temperature(MilliC temp) { ambient_ = temp; }
    // Every other conversion reads higher by this much. A real sensor never shows
    // the same value for hours; one that does counts as stuck.
    void set_ripple(MilliC ripple) { ripple_ = ripple; }
    void set_fault(Fault fault) { fault_ = fault; }
    // The next `reads` scratchpad reads have one flipped bit.
    void corrupt_next_reads(int reads) { corrupt_reads_ = reads; }
    // Brown-out: the scratchpad returns to 85 C. The next `conversions` convert
    // commands are lost, as happens while the supply is still rising.
    void power_on(int lost_conversions = 0);

    Reset reset() override;
    bool write(const uint8_t* data, size_t len) override;
    bool read(uint8_t* data, size_t len) override;

private:
    void store(int16_t raw);

    std::array<uint8_t, 9> scratchpad_{};
    MilliC ambient_ = 4000;
    MilliC ripple_ = 0;
    bool ripple_up_ = false;
    Fault fault_ = Fault::kNone;
    int corrupt_reads_ = 0;
    int lost_conversions_ = 0;
    bool selected_ = false;
    bool reading_ = false;
};

}  // namespace csm::sim
