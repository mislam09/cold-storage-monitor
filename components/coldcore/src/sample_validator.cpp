#include "coldcore/sample_validator.hpp"

#include <cstdlib>

namespace csm {
namespace {

constexpr MilliC kPowerOn = 85000;
// Sensor noise and quantisation, so that short intervals do not turn a few
// LSBs of jitter into a rate violation.
constexpr int64_t kRateMargin = 500;
// A single wild value is noise. The same new level three times in a row is a
// real step, for example a probe that was moved to another shelf.
constexpr int kAgreeingToAccept = 3;

}  // namespace

bool SampleValidator::reachable(const Point& from, MilliC temp, uint64_t up_ms, const Config& config) {
    const int64_t elapsed_ms = static_cast<int64_t>(up_ms - from.up_ms);
    const int64_t allowed = kRateMargin + config.max_rate_per_min * elapsed_ms / 60000;
    return std::llabs(static_cast<int64_t>(temp) - from.temp) <= allowed;
}

SensorResult SampleValidator::check(const SensorResult& raw, uint64_t up_ms, const Config& config) {
    if (raw.status != SensorStatus::kOk) return raw;

    // The scratchpad holds exactly 85 C after a power-on reset. Believe it only
    // if the last good value makes it possible.
    if (raw.temp == kPowerOn &&
        !(accepted_.valid && reachable(accepted_, raw.temp, up_ms, config))) {
        return {SensorStatus::kPowerOnValue, 0};
    }

    if (!has_last_raw_ || raw.temp != last_raw_) {
        last_raw_ = raw.temp;
        unchanged_since_ms_ = up_ms;
        has_last_raw_ = true;
    }

    if (raw.temp < config.range_min || raw.temp > config.range_max) {
        return {SensorStatus::kOutOfRange, 0};
    }

    if (config.stuck_after_s > 0 && up_ms - unchanged_since_ms_ >= config.stuck_after_s * 1000ull) {
        return {SensorStatus::kStuck, 0};
    }

    if (accepted_.valid && !reachable(accepted_, raw.temp, up_ms, config)) {
        const bool agrees = candidate_.valid && reachable(candidate_, raw.temp, up_ms, config);
        agreeing_ = agrees ? agreeing_ + 1 : 1;
        candidate_ = {raw.temp, up_ms, true};
        if (agreeing_ < kAgreeingToAccept) return {SensorStatus::kImplausibleRate, 0};
    }

    accepted_ = {raw.temp, up_ms, true};
    candidate_.valid = false;
    agreeing_ = 0;
    return raw;
}

}  // namespace csm
