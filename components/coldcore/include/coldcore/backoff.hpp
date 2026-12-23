#pragma once

#include <algorithm>
#include <cstdint>

namespace csm {

class Random {
public:
    virtual ~Random() = default;
    virtual uint32_t next() = 0;
};

// Exponential backoff with jitter. The delay is drawn from the upper half of
// the current ceiling: spread enough to keep a fleet from reconnecting in step
// after a broker restart, and never close to zero.
class Backoff {
public:
    constexpr Backoff(uint32_t first_ms, uint32_t max_ms) : first_ms_(first_ms), max_ms_(max_ms) {}

    uint32_t next_delay_ms(Random& random) {
        const uint32_t ceiling = ceiling_ms_ == 0 ? first_ms_ : ceiling_ms_;
        ceiling_ms_ = ceiling > max_ms_ / 2 ? max_ms_ : ceiling * 2;
        const uint32_t half = ceiling / 2;
        return ceiling - half + random.next() % (half + 1);
    }

    void reset() { ceiling_ms_ = 0; }

private:
    uint32_t first_ms_;
    uint32_t max_ms_;
    uint32_t ceiling_ms_ = 0;
};

}  // namespace csm
