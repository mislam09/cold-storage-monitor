#include <unity.h>

#include <cstring>

#include "coldcore/config.hpp"

using namespace csm;

namespace {

char error[96];

void accept(const char* text, Config& config) {
    error[0] = '\0';
    TEST_ASSERT_TRUE_MESSAGE(apply_config(text, config, error, sizeof error), error);
}

void reject(const char* text, const char* reason, const Config& start = {}) {
    Config config = start;
    TEST_ASSERT_FALSE_MESSAGE(apply_config(text, config, error, sizeof error), text);
    TEST_ASSERT_NOT_NULL_MESSAGE(std::strstr(error, reason), error);
    TEST_ASSERT_TRUE_MESSAGE(config == start, "a rejected message must change nothing");
}

void test_partial_update_keeps_other_keys() {
    Config config;
    accept("high_c=6.5 delay_s=600", config);
    TEST_ASSERT_EQUAL_INT32(6500, config.high);
    TEST_ASSERT_EQUAL_UINT32(600, config.delay_s);
    TEST_ASSERT_EQUAL_INT32(2000, config.low);
}

void test_separators_and_signs() {
    Config config;
    accept("  low_c=-25;high_c=-15.125,\r\n hysteresis_c=0.5\t", config);
    TEST_ASSERT_EQUAL_INT32(-25000, config.low);
    TEST_ASSERT_EQUAL_INT32(-15125, config.high);
    accept("", config);
    TEST_ASSERT_EQUAL_INT32(-15125, config.high);
}

void test_order_of_keys_does_not_matter() {
    // Moving both limits upwards passes through low > old high.
    Config config;
    accept("low_c=15 high_c=25", config);
    TEST_ASSERT_EQUAL_INT32(15000, config.low);
}

void test_malformed_numbers() {
    for (const char* text : {"high_c=", "high_c=8,5", "high_c=8.5C", "high_c=1e1", "high_c=nan", "high_c=0x8", "high_c=--8",
                             "high_c=8.0.0", "high_c=.", "high_c=8.1234", "interval_s=60.5", "high_c=99999999999999999999"}) {
        Config config;
        TEST_ASSERT_FALSE_MESSAGE(apply_config(text, config, error, sizeof error), text);
        TEST_ASSERT_TRUE_MESSAGE(config == Config{}, text);
    }
}

void test_ranges_and_unknown_keys() {
    reject("interval_s=0", "out of range");
    reject("interval_s=-5", "out of range");
    reject("high_c=126", "out of range");
    reject("hihg_c=8", "unknown key: hihg_c=8");
    reject("high_c", "expected key=value");
    reject("high_c=7 bogus=1", "unknown key");
}

void test_inconsistent_combinations() {
    reject("low_c=8", "low_c must be below high_c");
    reject("hysteresis_c=3", "no normal band");
    reject("range_max_c=8", "must enclose");
    reject("interval_s=1 delay_s=3600", "too many samples");
    Config fast;
    accept("interval_s=1 delay_s=60", fast);
    reject("delay_s=3600", "too many samples", fast);
}

void test_text_round_trip() {
    Config config;
    accept("low_c=-0.250 high_c=6.125 interval_s=10 delay_s=120 stuck_after_s=0 max_rate_c_per_min=2.5", config);
    char text[kConfigTextMax];
    TEST_ASSERT_GREATER_THAN(0, format_config(config, text, sizeof text));
    Config copy;
    accept(text, copy);
    TEST_ASSERT_TRUE(copy == config);
}

void test_longest_text_fits() {
    Config config;
    config.interval_s = config.delay_s = config.fault_samples = config.stuck_after_s = 604800;
    config.high = config.low = config.hysteresis = config.range_min = config.range_max = -125000;
    config.max_rate_per_min = 600000;
    char text[kConfigTextMax];
    TEST_ASSERT_GREATER_THAN(0, format_config(config, text, sizeof text));
    TEST_ASSERT_EQUAL(0, format_config(config, text, 40));
}

}  // namespace

void setUp() {}
void tearDown() {}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_partial_update_keeps_other_keys);
    RUN_TEST(test_separators_and_signs);
    RUN_TEST(test_order_of_keys_does_not_matter);
    RUN_TEST(test_malformed_numbers);
    RUN_TEST(test_ranges_and_unknown_keys);
    RUN_TEST(test_inconsistent_combinations);
    RUN_TEST(test_text_round_trip);
    RUN_TEST(test_longest_text_fits);
    return UNITY_END();
}
