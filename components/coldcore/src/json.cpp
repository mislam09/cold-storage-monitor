#include "coldcore/json.hpp"

#include <cinttypes>
#include <cstdarg>
#include <cstdio>

namespace csm {

void JsonWriter::raw(const char* format, ...) {
    if (overflow_) return;
    va_list args;
    va_start(args, format);
    const int n = std::vsnprintf(buffer_ + used_, size_ - used_, format, args);
    va_end(args);
    if (n < 0 || static_cast<size_t>(n) >= size_ - used_) {
        overflow_ = true;
        return;
    }
    used_ += static_cast<size_t>(n);
}

void JsonWriter::quoted(const char* value) {
    raw("\"");
    for (const char* p = value; *p != '\0'; ++p) {
        const auto c = static_cast<unsigned char>(*p);
        if (c == '"' || c == '\\') {
            raw("\\%c", c);
        } else if (c < 0x20) {
            raw("\\u%04x", c);
        } else {
            raw("%c", c);
        }
    }
    raw("\"");
}

void JsonWriter::prefix(const char* key) {
    if (need_comma_) raw(",");
    need_comma_ = true;
    if (key != nullptr) {
        quoted(key);
        raw(":");
    }
}

JsonWriter& JsonWriter::begin(const char* key) {
    prefix(key);
    raw("{");
    need_comma_ = false;
    return *this;
}

JsonWriter& JsonWriter::end() {
    raw("}");
    need_comma_ = true;
    return *this;
}

JsonWriter& JsonWriter::array(const char* key) {
    prefix(key);
    raw("[");
    need_comma_ = false;
    return *this;
}

JsonWriter& JsonWriter::end_array() {
    raw("]");
    need_comma_ = true;
    return *this;
}

JsonWriter& JsonWriter::text(const char* key, const char* value) {
    prefix(key);
    quoted(value);
    return *this;
}

JsonWriter& JsonWriter::number(const char* key, int64_t value) {
    prefix(key);
    raw("%" PRId64, value);
    return *this;
}

JsonWriter& JsonWriter::hex(const char* key, uint32_t value) {
    prefix(key);
    raw("\"%08" PRIx32 "\"", value);
    return *this;
}

JsonWriter& JsonWriter::temperature(const char* key, MilliC value) {
    prefix(key);
    const uint32_t magnitude = static_cast<uint32_t>(value < 0 ? -value : value);
    raw("%s%" PRIu32 ".%03" PRIu32, value < 0 ? "-" : "", magnitude / 1000, magnitude % 1000);
    return *this;
}

JsonWriter& JsonWriter::flag(const char* key, bool value) {
    prefix(key);
    raw("%s", value ? "true" : "false");
    return *this;
}

namespace {

void write_identity(JsonWriter& json, uint32_t log_id, uint32_t seq, const Stamp& at, bool simulated) {
    json.hex("log", log_id).number("seq", seq).number("boot", at.boot);
    json.number("up_ms", static_cast<int64_t>(at.up_ms));
    if (at.epoch_s != 0) json.number("ts", at.epoch_s);
    if (simulated) json.flag("sim", true);
}

void write_conditions(JsonWriter& json, const char* key, uint8_t mask) {
    json.array(key);
    for (size_t i = 0; i < kConditions; ++i) {
        const auto c = static_cast<Condition>(i);
        if (mask & mask_of(c)) json.text(nullptr, to_string(c));
    }
    json.end_array();
}

}  // namespace

size_t encode_reading(uint32_t log_id, uint32_t seq, const Reading& r, char* out, size_t size) {
    JsonWriter json(out, size);
    json.begin();
    write_identity(json, log_id, seq, r.at, r.simulated);
    if (r.status == SensorStatus::kOk) {
        json.temperature("temp_c", r.temp);
    } else {
        json.text("fault", to_string(r.status));
    }
    json.end();
    return json.length();
}

size_t encode_event(uint32_t log_id, uint32_t seq, const Event& e, char* out, size_t size) {
    JsonWriter json(out, size);
    json.begin();
    write_identity(json, log_id, seq, e.at, e.simulated);
    json.hex("readings_log", e.readings_log).number("reading", e.reading_seq);
    if (e.kind == EventKind::kTimeSync) {
        json.text("type", "time").number("step_s", e.clock_step_s);
        if (e.clock_was_confirmed) json.flag("was_confirmed", true);
        json.number("interval_s", e.interval_s).end();
        return json.length();
    }
    if (e.kind == EventKind::kConfig) {
        json.text("type", "config")
            .temperature("high_c", e.rules.high)
            .temperature("low_c", e.rules.low)
            .temperature("hysteresis_c", e.rules.hysteresis)
            .number("delay_s", e.rules.delay_s)
            .number("fault_samples", e.rules.fault_samples)
            .number("interval_s", e.interval_s)
            .end();
        return json.length();
    }
    json.text("type", "alert");
    write_conditions(json, "raised", e.raised);
    write_conditions(json, "cleared", e.cleared);
    uint8_t active = 0;
    for (size_t i = 0; i < kConditions; ++i) {
        if (e.state.raise_id[i] != 0) active |= static_cast<uint8_t>(1u << i);
    }
    write_conditions(json, "active", active);
    if (e.status == SensorStatus::kOk) {
        json.temperature("temp_c", e.temp);
    } else {
        json.text("fault", to_string(e.status));
    }
    const uint8_t changed = e.raised | e.cleared;
    if (changed & mask_of(Condition::kHigh)) {
        json.temperature("high_c", e.rules.high).temperature("high_peak_c", e.state.peak[0]);
    }
    if (changed & mask_of(Condition::kLow)) {
        json.temperature("low_c", e.rules.low).temperature("low_peak_c", e.state.peak[1]);
    }
    json.number("interval_s", e.interval_s).end();
    return json.length();
}

size_t encode_unreadable(const char* stream, uint32_t log_id, uint32_t first, uint32_t last, char* out,
                         size_t size) {
    JsonWriter json(out, size);
    json.begin().text("stream", stream).hex("log", log_id).number("first", first).number("last", last).end();
    return json.length();
}

}  // namespace csm
