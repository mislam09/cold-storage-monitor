#pragma once

#include <cstdint>

#include "coldcore/config.hpp"
#include "coldcore/record.hpp"

namespace csm {

struct Transitions {
    uint8_t raised = 0;   // mask_of(Condition)
    uint8_t cleared = 0;  // mask_of(Condition)
    bool any() const { return (raised | cleared) != 0; }
};

// Alert rules. A pure function of the previous state, one reading and the time
// since the reading before it, so that replaying stored readings after a
// restart gives the same result as having stayed up.
//
// High and low:
//  - The excursion clock starts at the first reading beyond the limit and stops
//    only when the temperature is back inside by the hysteresis. A compartment
//    that hovers around the limit therefore still raises an alert.
//  - The alert is raised by a reading beyond the limit once the clock has run
//    for delay_s.
//  - It clears at the first reading inside by the hysteresis.
//  - A sensor fault neither clears an alert nor stops the clock.
// Sensor fault: raised after fault_samples faults in a row, cleared after as
// many good readings in a row.
//
// The caller must store a non-zero raise_id for every raised condition.
Transitions evaluate_alerts(const Reading& reading, uint32_t elapsed_s, const Config& config,
                            AlertState& state);

}  // namespace csm
