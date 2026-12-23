#include "partition_flash.hpp"

PartitionFlash::PartitionFlash(const char* label)
    : partition_(esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label)) {}

uint32_t PartitionFlash::sector_count() const {
    return partition_ == nullptr ? 0 : partition_->size / kSectorSize;
}

bool PartitionFlash::read(uint32_t addr, void* dst, size_t len) {
    return partition_ != nullptr && esp_partition_read(partition_, addr, dst, len) == ESP_OK;
}

bool PartitionFlash::write(uint32_t addr, const void* src, size_t len) {
    return partition_ != nullptr && esp_partition_write(partition_, addr, src, len) == ESP_OK;
}

bool PartitionFlash::erase_sector(uint32_t index) {
    return partition_ != nullptr &&
           esp_partition_erase_range(partition_, index * kSectorSize, kSectorSize) == ESP_OK;
}
