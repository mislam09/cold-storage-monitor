#include "coldcore/record.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

namespace csm {
namespace {

static_assert(std::endian::native == std::endian::little, "flash layout is little-endian");

struct __attribute__((packed)) FlashStamp {
    uint32_t boot;
    uint32_t up_ms_low;
    uint16_t up_ms_high;
};

struct __attribute__((packed)) FlashReading {
    FlashStamp at;
    uint8_t status;
    uint8_t flags;
    int32_t temp;
    uint32_t epoch_s;
};
static_assert(sizeof(FlashReading) == sizeof(ReadingBytes));

struct __attribute__((packed)) FlashEvent {
    FlashStamp at;
    uint8_t kind_flags;
    uint8_t transitions;  // or clock_was_confirmed, depending on the kind
    uint32_t epoch_s;
    int32_t value;  // temp or clock_step_s, depending on the kind
    uint32_t reading_seq;
    uint32_t readings_log;
    uint32_t raise_id[kConditions];
    uint16_t progress[kConditions];
    int16_t peak_centi[2];
    int32_t high;
    int32_t low;
    int32_t hysteresis;
    uint16_t delay_s;
    uint16_t interval_s;
    uint8_t fault_samples;
    uint8_t status;
};
static_assert(sizeof(FlashEvent) == sizeof(EventBytes));

constexpr uint8_t kSimulated = 0x80;

FlashStamp pack_stamp(const Stamp& s) {
    return {s.boot, static_cast<uint32_t>(s.up_ms), static_cast<uint16_t>(s.up_ms >> 32)};
}

Stamp unpack_stamp(const FlashStamp& f, uint32_t epoch_s) {
    return {f.boot, (static_cast<uint64_t>(f.up_ms_high) << 32) | f.up_ms_low, epoch_s};
}

int16_t to_centi(MilliC t) {
    return static_cast<int16_t>(std::clamp<int32_t>((t + (t < 0 ? -5 : 5)) / 10, INT16_MIN, INT16_MAX));
}

}  // namespace

const char* to_string(SensorStatus status) {
    switch (status) {
        case SensorStatus::kOk: return "ok";
        case SensorStatus::kNoDevice: return "no_device";
        case SensorStatus::kBusShorted: return "bus_shorted";
        case SensorStatus::kCrcMismatch: return "crc_mismatch";
        case SensorStatus::kPowerOnValue: return "power_on_value";
        case SensorStatus::kOutOfRange: return "out_of_range";
        case SensorStatus::kStuck: return "stuck";
        case SensorStatus::kImplausibleRate: return "implausible_rate";
    }
    return "unknown";
}

const char* to_string(Condition condition) {
    switch (condition) {
        case Condition::kHigh: return "high";
        case Condition::kLow: return "low";
        case Condition::kSensorFault: return "sensor_fault";
    }
    return "unknown";
}

ReadingBytes pack(const Reading& r) {
    const FlashReading f{pack_stamp(r.at), static_cast<uint8_t>(r.status),
                         static_cast<uint8_t>(r.simulated ? kSimulated : 0),
                         // Not a plausible number, so that a fault cannot be
                         // mistaken for a temperature in a raw flash dump.
                         r.status == SensorStatus::kOk ? r.temp : INT32_MIN, r.at.epoch_s};
    return std::bit_cast<ReadingBytes>(f);
}

Reading unpack(const ReadingBytes& bytes) {
    const auto f = std::bit_cast<FlashReading>(bytes);
    return {unpack_stamp(f.at, f.epoch_s), static_cast<SensorStatus>(f.status), f.temp,
            (f.flags & kSimulated) != 0};
}

EventBytes pack(const Event& e) {
    FlashEvent f{};
    f.at = pack_stamp(e.at);
    f.kind_flags = static_cast<uint8_t>(static_cast<uint8_t>(e.kind) | (e.simulated ? kSimulated : 0));
    f.transitions = e.kind == EventKind::kTimeSync ? static_cast<uint8_t>(e.clock_was_confirmed)
                                                   : static_cast<uint8_t>(e.raised | (e.cleared << 4));
    f.epoch_s = e.at.epoch_s;
    f.value = e.kind == EventKind::kTimeSync ? e.clock_step_s : e.temp;
    f.reading_seq = e.reading_seq;
    f.readings_log = e.readings_log;
    // apply_config() keeps these within the width of the fields.
    f.high = e.rules.high;
    f.low = e.rules.low;
    f.hysteresis = e.rules.hysteresis;
    f.delay_s = static_cast<uint16_t>(e.rules.delay_s);
    f.fault_samples = static_cast<uint8_t>(e.rules.fault_samples);
    f.interval_s = static_cast<uint16_t>(e.interval_s);
    f.status = static_cast<uint8_t>(e.status);
    for (size_t i = 0; i < kConditions; ++i) {
        f.raise_id[i] = e.state.raise_id[i];
        f.progress[i] = e.state.progress[i];
    }
    for (size_t i = 0; i < 2; ++i) {
        f.peak_centi[i] = to_centi(e.state.peak[i]);
    }
    return std::bit_cast<EventBytes>(f);
}

Event unpack(const EventBytes& bytes) {
    const auto f = std::bit_cast<FlashEvent>(bytes);
    Event e;
    e.at = unpack_stamp(f.at, f.epoch_s);
    e.kind = static_cast<EventKind>(f.kind_flags & ~kSimulated);
    e.simulated = (f.kind_flags & kSimulated) != 0;
    e.status = static_cast<SensorStatus>(f.status);
    if (e.kind == EventKind::kTimeSync) {
        e.clock_step_s = f.value;
        e.clock_was_confirmed = f.transitions != 0;
    } else {
        e.raised = f.transitions & 0x0F;
        e.cleared = f.transitions >> 4;
        e.temp = f.value;
    }
    e.reading_seq = f.reading_seq;
    e.readings_log = f.readings_log;
    e.rules = {f.high, f.low, f.hysteresis, f.delay_s, f.fault_samples};
    e.interval_s = f.interval_s;
    for (size_t i = 0; i < kConditions; ++i) {
        e.state.raise_id[i] = f.raise_id[i];
        e.state.progress[i] = f.progress[i];
    }
    for (size_t i = 0; i < 2; ++i) {
        e.state.peak[i] = f.peak_centi[i] * 10;
    }
    return e;
}

}  // namespace csm
