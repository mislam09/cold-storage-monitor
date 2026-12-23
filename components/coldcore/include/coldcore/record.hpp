#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace csm {

// Temperatures are integers in thousandths of a degree Celsius throughout.
using MilliC = int32_t;

enum class SensorStatus : uint8_t {
    kOk = 0,
    kNoDevice = 1,         // no presence pulse, or the bus floats high
    kBusShorted = 2,       // the data line stays low
    kCrcMismatch = 3,      // still wrong after retries
    kPowerOnValue = 4,     // 85 C: the sensor reset and never converted
    kOutOfRange = 5,       // outside the configured plausible range
    kStuck = 6,            // identical value for longer than plausible
    kImplausibleRate = 7,  // changed faster than the installation allows
};

const char* to_string(SensorStatus status);

// Time since boot orders readings and never jumps. Wall-clock time is attached
// only if the clock was synchronised when the record was made.
struct Stamp {
    uint32_t boot = 0;
    uint64_t up_ms = 0;
    uint32_t epoch_s = 0;  // 0: not synchronised
};

struct Reading {
    Stamp at;
    SensorStatus status = SensorStatus::kOk;
    MilliC temp = 0;  // meaningful only if status is kOk
    bool simulated = false;
};

enum class Condition : uint8_t { kHigh = 0, kLow = 1, kSensorFault = 2 };
constexpr size_t kConditions = 3;

const char* to_string(Condition condition);

constexpr uint8_t mask_of(Condition c) { return static_cast<uint8_t>(1u << static_cast<uint8_t>(c)); }

// Everything the alert logic must remember between two samples.
struct AlertState {
    // Sequence number of the event that raised the alert; 0: not active.
    std::array<uint32_t, kConditions> raise_id{};
    // kHigh, kLow: seconds spent in excursion plus one; 0: no excursion.
    // kSensorFault: consecutive samples that argue for changing state.
    std::array<uint16_t, kConditions> progress{};
    // Worst temperature of the current or pending excursion (kHigh, kLow).
    std::array<MilliC, 2> peak{};

    bool active(Condition c) const { return raise_id[static_cast<size_t>(c)] != 0; }
};

// The part of the configuration that decides about alerts.
struct AlertRules {
    MilliC high = 8000;
    MilliC low = 2000;
    MilliC hysteresis = 500;
    uint32_t delay_s = 900;
    uint32_t fault_samples = 3;

    bool operator==(const AlertRules&) const = default;
};

enum class EventKind : uint8_t { kAlert = 1, kTimeSync = 2, kConfig = 3 };

// Every event carries the full alert state after it was applied, and the rules
// that hold from then on. The newest event therefore restores the state after a
// restart, and a state change and its notification are one flash write.
struct Event {
    Stamp at;
    EventKind kind = EventKind::kAlert;
    uint8_t raised = 0;   // mask_of(Condition)
    uint8_t cleared = 0;  // mask_of(Condition)
    SensorStatus status = SensorStatus::kOk;
    MilliC temp = 0;           // kAlert: the sample that caused the change, if status is kOk
    int32_t clock_step_s = 0;  // kTimeSync: change against the previous clock, 0 for the first
    bool clock_was_confirmed = false;  // kTimeSync: a second answer had agreed with the previous clock
    AlertRules rules;
    uint32_t interval_s = 0;
    uint32_t readings_log = 0;  // id of the log that reading_seq refers to
    uint32_t reading_seq = 0;   // the last reading this state includes
    AlertState state;
    bool simulated = false;
};

using ReadingBytes = std::array<uint8_t, 20>;
using EventBytes = std::array<uint8_t, 68>;

ReadingBytes pack(const Reading& reading);
Reading unpack(const ReadingBytes& bytes);
EventBytes pack(const Event& event);
Event unpack(const EventBytes& bytes);

}  // namespace csm
