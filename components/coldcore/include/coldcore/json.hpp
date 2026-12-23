#pragma once

#include <cstddef>
#include <cstdint>

#include "coldcore/record.hpp"

namespace csm {

// Appends JSON to a fixed buffer. After an overflow length() is 0, so a
// truncated document can never be sent.
class JsonWriter {
public:
    JsonWriter(char* buffer, size_t size) : buffer_(buffer), size_(size) {}

    JsonWriter& begin(const char* key = nullptr);
    JsonWriter& end();
    JsonWriter& array(const char* key);
    JsonWriter& end_array();
    JsonWriter& text(const char* key, const char* value);  // key may be null inside an array
    JsonWriter& number(const char* key, int64_t value);
    JsonWriter& hex(const char* key, uint32_t value);
    JsonWriter& temperature(const char* key, MilliC value);
    JsonWriter& flag(const char* key, bool value);

    size_t length() const { return overflow_ ? 0 : used_; }

private:
    void raw(const char* format, ...) __attribute__((format(printf, 2, 3)));
    void quoted(const char* value);
    void prefix(const char* key);

    char* buffer_;
    size_t size_;
    size_t used_ = 0;
    bool overflow_ = false;
    bool need_comma_ = false;
};

// Largest message either encoder can produce.
constexpr size_t kMessageMax = 448;

// All return the length, or 0 if the buffer is too small.
size_t encode_reading(uint32_t log_id, uint32_t seq, const Reading& reading, char* out, size_t size);
size_t encode_event(uint32_t log_id, uint32_t seq, const Event& event, char* out, size_t size);
size_t encode_unreadable(const char* stream, uint32_t log_id, uint32_t first, uint32_t last, char* out,
                         size_t size);

}  // namespace csm
