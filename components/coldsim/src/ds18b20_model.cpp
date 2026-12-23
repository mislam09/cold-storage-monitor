#include "coldsim/ds18b20_model.hpp"

#include <algorithm>
#include <cstring>

#include "coldcore/crc.hpp"

namespace csm::sim {

void Ds18b20Model::power_on(int lost_conversions) {
    lost_conversions_ = lost_conversions;
    store(85 * 16);
}

void Ds18b20Model::store(int16_t raw) {
    scratchpad_ = {static_cast<uint8_t>(raw), static_cast<uint8_t>(raw >> 8), 0x4B, 0x46, 0x7F,
                   0xFF, 0x0C, 0x10, 0};
    scratchpad_[8] = crc8_maxim(scratchpad_.data(), 8);
}

OneWireBus::Reset Ds18b20Model::reset() {
    selected_ = reading_ = false;
    if (fault_ == Fault::kDisconnected) return Reset::kSilence;
    return fault_ == Fault::kShorted ? Reset::kLineLow : Reset::kPresence;
}

bool Ds18b20Model::write(const uint8_t* data, size_t len) {
    if (fault_ == Fault::kShortedInWrite) return false;
    for (size_t i = 0; i < len; ++i) {
        if (!selected_) {
            selected_ = data[i] == 0xCC;
        } else if (data[i] == 0x44) {
            if (lost_conversions_ > 0) {
                --lost_conversions_;
            } else if (fault_ != Fault::kFrozen) {
                ripple_up_ = !ripple_up_;
                store(static_cast<int16_t>((ambient_ + (ripple_up_ ? ripple_ : 0)) * 2 / 125));
            }
        } else if (data[i] == 0xBE) {
            reading_ = true;
        }
    }
    return true;
}

bool Ds18b20Model::read(uint8_t* data, size_t len) {
    if (fault_ == Fault::kShorted || fault_ == Fault::kShortedInRead) {
        std::memset(data, 0x00, len);
        return true;
    }
    std::memset(data, 0xFF, len);
    if (fault_ == Fault::kDisconnected || !reading_) return true;
    std::copy_n(scratchpad_.begin(), std::min(len, scratchpad_.size()), data);
    if (fault_ == Fault::kNoisy || corrupt_reads_ > 0) {
        data[0] ^= 0x10;
        if (corrupt_reads_ > 0) --corrupt_reads_;
    }
    return true;
}

}  // namespace csm::sim
