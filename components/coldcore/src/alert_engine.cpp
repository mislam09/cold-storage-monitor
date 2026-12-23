#include "coldcore/alert_engine.hpp"

#include <algorithm>

namespace csm {
namespace {

constexpr uint32_t kProgressMax = UINT16_MAX;

void evaluate_limit(Condition condition, const Reading& reading, uint32_t elapsed_s,
                    const AlertRules& rules, AlertState& state, Transitions& out) {
    const auto i = static_cast<size_t>(condition);
    const bool high = condition == Condition::kHigh;
    uint16_t& progress = state.progress[i];
    MilliC& peak = state.peak[i];
    const bool ok = reading.status == SensorStatus::kOk;

    if (progress > 0) {
        progress = static_cast<uint16_t>(
            std::min<uint64_t>(static_cast<uint64_t>(progress) + elapsed_s, kProgressMax));
    }
    if (!ok) return;

    const MilliC limit = high ? rules.high : rules.low;
    // Positive: beyond the limit.
    const MilliC excess = high ? reading.temp - limit : limit - reading.temp;

    if (excess > 0 && progress == 0) {
        progress = 1;
        peak = reading.temp;
    }
    if (progress == 0) return;

    if (excess <= -rules.hysteresis) {
        if (state.active(condition)) out.cleared |= mask_of(condition);
        progress = 0;
        return;
    }
    peak = high ? std::max(peak, reading.temp) : std::min(peak, reading.temp);
    if (excess > 0 && !state.active(condition) && progress - 1u >= rules.delay_s) {
        out.raised |= mask_of(condition);
    }
}

void evaluate_fault(const Reading& reading, const AlertRules& rules, AlertState& state,
                    Transitions& out) {
    const bool faulty = reading.status != SensorStatus::kOk;
    const bool active = state.active(Condition::kSensorFault);
    uint16_t& progress = state.progress[static_cast<size_t>(Condition::kSensorFault)];
    if (faulty == active) {
        progress = 0;
        return;
    }
    if (++progress < rules.fault_samples) return;
    progress = 0;
    (active ? out.cleared : out.raised) |= mask_of(Condition::kSensorFault);
}

}  // namespace

Transitions evaluate_alerts(const Reading& reading, uint32_t elapsed_s, const AlertRules& rules,
                            AlertState& state) {
    Transitions out;
    evaluate_limit(Condition::kHigh, reading, elapsed_s, rules, state, out);
    evaluate_limit(Condition::kLow, reading, elapsed_s, rules, state, out);
    evaluate_fault(reading, rules, state, out);
    for (size_t i = 0; i < kConditions; ++i) {
        if (out.cleared & (1u << i)) state.raise_id[i] = 0;
    }
    return out;
}

}  // namespace csm
