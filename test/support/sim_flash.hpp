#pragma once

#include <cstdint>
#include <cstring>
#include <mutex>
#include <random>
#include <vector>

#include "coldcore/flash.hpp"

namespace csm::test {

class StdLock final : public Lock {
public:
    void lock() override { mutex_.lock(); }
    void unlock() override { mutex_.unlock(); }

private:
    std::mutex mutex_;
};

struct PowerCut {};

// Shared by all flash regions of one simulated device. Counts write and erase
// operations and interrupts the chosen one.
class PowerSupply {
public:
    // How far the interrupted operation got.
    enum class Tear { kNotStarted, kPrefix, kPrefixPartialByte, kRandomBits, kAllButLastByte, kComplete };
    static constexpr int kTears = 6;

    void cut_at(uint64_t operation, Tear tear) {
        cut_at_ = operation;
        tear_ = tear;
        armed_ = true;
    }
    void disarm() { armed_ = false; }

    bool interrupts_next() { return ++operations_ == cut_at_ && armed_; }
    Tear tear() const { return tear_; }
    uint64_t operations() const { return operations_; }

private:
    uint64_t operations_ = 0;
    uint64_t cut_at_ = 0;
    Tear tear_ = Tear::kNotStarted;
    bool armed_ = false;
};

// NOR flash: a write can only clear bits, an erase sets a sector to 0xFF. An
// interrupted operation leaves the cells in one of several partial states and
// throws PowerCut.
class SimFlash final : public Flash {
public:
    SimFlash(uint32_t sectors, PowerSupply& power, uint32_t seed = 1)
        : cells_(sectors * kSectorSize, 0xFF), erases_(sectors, 0), power_(power), random_(seed) {}

    uint32_t sector_count() const override { return static_cast<uint32_t>(erases_.size()); }

    bool read(uint32_t addr, void* dst, size_t len) override {
        if (fail_reads || addr + len > cells_.size()) return false;
        std::memcpy(dst, cells_.data() + addr, len);
        return true;
    }

    bool write(uint32_t addr, const void* src, size_t len) override {
        if (fail_writes || addr + len > cells_.size()) return false;
        const auto* bytes = static_cast<const uint8_t*>(src);
        // Setting a bit that is already 0 back to 1 has no effect on real NOR.
        // Code that tries has lost track of what it erased.
        for (size_t i = 0; i < len; ++i) {
            if ((bytes[i] & ~cells_[addr + i]) != 0) ++illegal_writes;
        }
        if (power_.interrupts_next()) {
            tear_write(addr, bytes, len);
            throw PowerCut{};
        }
        for (size_t i = 0; i < len; ++i) cells_[addr + i] &= bytes[i];
        for (const uint32_t stuck : stuck_low_bytes) cells_[stuck] = 0;
        return true;
    }

    bool erase_sector(uint32_t index) override {
        if (fail_erases || index >= erases_.size()) return false;
        uint8_t* sector = cells_.data() + index * kSectorSize;
        ++erases_[index];
        if (power_.interrupts_next()) {
            tear_erase(sector);
            throw PowerCut{};
        }
        std::memset(sector, 0xFF, kSectorSize);
        for (const uint32_t stuck : stuck_low_bytes) cells_[stuck] = 0;
        return true;
    }

    std::vector<uint8_t>& cells() { return cells_; }
    const std::vector<uint32_t>& erases() const { return erases_; }

    bool fail_reads = false;
    bool fail_writes = false;
    bool fail_erases = false;
    std::vector<uint32_t> stuck_low_bytes;  // worn cells that no longer erase
    uint32_t illegal_writes = 0;

private:
    void tear_write(uint32_t addr, const uint8_t* bytes, size_t len) {
        size_t whole = 0;
        switch (power_.tear()) {
            case PowerSupply::Tear::kNotStarted: return;
            case PowerSupply::Tear::kPrefix: whole = random_() % len; break;
            case PowerSupply::Tear::kPrefixPartialByte:
                whole = random_() % len;
                cells_[addr + whole] &= static_cast<uint8_t>(bytes[whole] | random_());
                break;
            case PowerSupply::Tear::kRandomBits:
                for (size_t i = 0; i < len; ++i) {
                    cells_[addr + i] &= static_cast<uint8_t>(bytes[i] | random_());
                }
                return;
            case PowerSupply::Tear::kAllButLastByte: whole = len - 1; break;
            case PowerSupply::Tear::kComplete: whole = len; break;
        }
        for (size_t i = 0; i < whole; ++i) cells_[addr + i] &= bytes[i];
    }

    void tear_erase(uint8_t* sector) {
        size_t whole = 0;
        switch (power_.tear()) {
            case PowerSupply::Tear::kNotStarted: return;
            case PowerSupply::Tear::kPrefix: whole = random_() % kSectorSize; break;
            case PowerSupply::Tear::kPrefixPartialByte:
                whole = random_() % kSectorSize;
                sector[whole] |= static_cast<uint8_t>(random_());
                break;
            case PowerSupply::Tear::kRandomBits:
                for (size_t i = 0; i < kSectorSize; ++i) sector[i] |= static_cast<uint8_t>(random_());
                return;
            case PowerSupply::Tear::kAllButLastByte: whole = kSectorSize - 1; break;
            case PowerSupply::Tear::kComplete: whole = kSectorSize; break;
        }
        std::memset(sector, 0xFF, whole);
    }

    std::vector<uint8_t> cells_;
    std::vector<uint32_t> erases_;
    PowerSupply& power_;
    std::minstd_rand random_;
};

}  // namespace csm::test
