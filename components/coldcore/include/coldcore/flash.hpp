#pragma once

#include <cstddef>
#include <cstdint>

namespace csm {

// A region of NOR flash. Writes can only clear bits; erase sets a whole sector
// back to 0xFF. Implementations return false on a driver error.
class Flash {
public:
    static constexpr uint32_t kSectorSize = 4096;

    virtual ~Flash() = default;
    virtual uint32_t sector_count() const = 0;
    virtual bool read(uint32_t addr, void* dst, size_t len) = 0;
    virtual bool write(uint32_t addr, const void* src, size_t len) = 0;
    virtual bool erase_sector(uint32_t index) = 0;
};

// Injected so that the log can be shared between FreeRTOS tasks on the device
// and between std::threads in host tests.
class Lock {
public:
    virtual ~Lock() = default;
    virtual void lock() = 0;
    virtual void unlock() = 0;
};

}  // namespace csm
