#include "coldcore/config.hpp"

#include <cinttypes>
#include <cstdio>
#include <optional>

namespace csm {
namespace {

struct Key {
    const char* name;
    uint32_t Config::*seconds;  // integer keys
    MilliC Config::*milli;      // decimal keys
    int32_t min;
    int32_t max;
};

constexpr Key kKeys[] = {
    // A 12 bit conversion takes 750 ms, so one second is the shortest interval.
    {"interval_s", &Config::interval_s, nullptr, 1, 3600},
    {"high_c", nullptr, &Config::high, -55000, 125000},
    {"low_c", nullptr, &Config::low, -55000, 125000},
    {"hysteresis_c", nullptr, &Config::hysteresis, 0, 10000},
    {"delay_s", &Config::delay_s, nullptr, 0, 43200},
    {"fault_samples", &Config::fault_samples, nullptr, 1, 100},
    {"range_min_c", nullptr, &Config::range_min, -55000, 125000},
    {"range_max_c", nullptr, &Config::range_max, -55000, 125000},
    {"max_rate_c_per_min", nullptr, &Config::max_rate_per_min, 100, 600000},
    {"stuck_after_s", &Config::stuck_after_s, nullptr, 0, 604800},
};

constexpr std::string_view kSeparators = " \t\r\n,;";

// Fixed-point parser: optional sign, digits, and up to `decimals` fraction
// digits. Rejects everything else, including exponents and trailing text.
std::optional<int32_t> parse_fixed(std::string_view text, int decimals) {
    bool negative = false;
    if (!text.empty() && (text[0] == '-' || text[0] == '+')) {
        negative = text[0] == '-';
        text.remove_prefix(1);
    }
    int64_t value = 0;
    int digits = 0;
    int fraction = -1;
    for (const char c : text) {
        if (c == '.' && fraction < 0 && decimals > 0) {
            fraction = 0;
            continue;
        }
        if (c < '0' || c > '9') return std::nullopt;
        if (fraction >= 0 && ++fraction > decimals) return std::nullopt;
        value = value * 10 + (c - '0');
        if (value > INT32_MAX) return std::nullopt;
        ++digits;
    }
    if (digits == 0) return std::nullopt;
    for (int i = fraction < 0 ? 0 : fraction; i < decimals; ++i) value *= 10;
    if (value > INT32_MAX) return std::nullopt;
    return static_cast<int32_t>(negative ? -value : value);
}

const char* check_combination(const Config& c) {
    if (c.low >= c.high) return "low_c must be below high_c";
    if (c.high - c.low <= 2 * c.hysteresis) return "hysteresis_c leaves no normal band between the limits";
    if (c.range_min >= c.low || c.range_max <= c.high) return "range_min_c..range_max_c must enclose the limits";
    if (c.delay_s / c.interval_s > kMaxReplay) return "delay_s spans too many samples for this interval_s";
    return nullptr;
}

}  // namespace

bool apply_config(std::string_view text, Config& config, char* error, size_t error_size) {
    Config next = config;
    for (;;) {
        const size_t start = text.find_first_not_of(kSeparators);
        if (start == std::string_view::npos) break;
        text.remove_prefix(start);
        const std::string_view pair = text.substr(0, text.find_first_of(kSeparators));
        text.remove_prefix(pair.size());

        const int shown = static_cast<int>(pair.size() > 40 ? 40 : pair.size());
        const size_t equals = pair.find('=');
        if (equals == std::string_view::npos) {
            std::snprintf(error, error_size, "expected key=value: %.*s", shown, pair.data());
            return false;
        }
        const std::string_view name = pair.substr(0, equals);
        const Key* key = nullptr;
        for (const Key& k : kKeys) {
            if (name == k.name) key = &k;
        }
        if (key == nullptr) {
            std::snprintf(error, error_size, "unknown key: %.*s", shown, pair.data());
            return false;
        }
        const auto value = parse_fixed(pair.substr(equals + 1), key->milli ? 3 : 0);
        if (!value) {
            std::snprintf(error, error_size, "not a valid number: %.*s", shown, pair.data());
            return false;
        }
        if (*value < key->min || *value > key->max) {
            std::snprintf(error, error_size, "out of range: %.*s", shown, pair.data());
            return false;
        }
        if (key->milli) {
            next.*key->milli = *value;
        } else {
            next.*key->seconds = static_cast<uint32_t>(*value);
        }
    }
    if (const char* problem = check_combination(next)) {
        std::snprintf(error, error_size, "%s", problem);
        return false;
    }
    config = next;
    return true;
}

size_t format_config(const Config& config, char* out, size_t size) {
    size_t used = 0;
    for (const Key& key : kKeys) {
        int n;
        const char* gap = used == 0 ? "" : " ";
        if (key.milli) {
            const MilliC v = config.*key.milli;
            const uint32_t magnitude = static_cast<uint32_t>(v < 0 ? -v : v);
            n = std::snprintf(out + used, size - used, "%s%s=%s%" PRIu32 ".%03" PRIu32, gap, key.name,
                              v < 0 ? "-" : "", magnitude / 1000, magnitude % 1000);
        } else {
            n = std::snprintf(out + used, size - used, "%s%s=%" PRIu32, gap, key.name,
                              config.*key.seconds);
        }
        if (n < 0 || static_cast<size_t>(n) >= size - used) return 0;
        used += static_cast<size_t>(n);
    }
    return used;
}

}  // namespace csm
