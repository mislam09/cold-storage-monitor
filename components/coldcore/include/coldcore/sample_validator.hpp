#pragma once

#include <cstdint>

#include "coldcore/config.hpp"
#include "coldcore/ds18b20.hpp"

namespace csm {

// Decides whether a decoded sensor value can be believed. Values that cannot
// are replaced by a fault status.
class SampleValidator {
public:
    SensorResult check(const SensorResult& raw, uint64_t up_ms, const Config& config);

private:
    struct Point {
        MilliC temp = 0;
        uint64_t up_ms = 0;
        bool valid = false;
    };

    static bool reachable(const Point& from, MilliC temp, uint64_t up_ms, const Config& config);

    Point accepted_;       // last value that was believed
    Point candidate_;      // last value rejected for changing too fast
    int agreeing_ = 0;     // samples in a row that support the candidate
    MilliC last_raw_ = 0;  // for the stuck check
    uint64_t unchanged_since_ms_ = 0;
    bool has_last_raw_ = false;
};

}  // namespace csm
