#pragma once

#include "coldcore/flash.hpp"
#include "esp_partition.h"

// A data partition as raw NOR flash. Every write goes to the chip before the
// call returns.
class PartitionFlash final : public csm::Flash {
public:
    explicit PartitionFlash(const char* label);

    uint32_t sector_count() const override;
    bool read(uint32_t addr, void* dst, size_t len) override;
    bool write(uint32_t addr, const void* src, size_t len) override;
    bool erase_sector(uint32_t index) override;

private:
    const esp_partition_t* partition_;
};
