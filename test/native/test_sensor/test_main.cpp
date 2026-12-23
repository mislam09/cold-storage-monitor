#include <unity.h>

#include "coldcore/config.hpp"
#include "coldcore/crc.hpp"
#include "coldcore/ds18b20.hpp"
#include "coldcore/sample_validator.hpp"
#include "coldsim/ds18b20_model.hpp"

using namespace csm;
using Fault = sim::Ds18b20Model::Fault;

namespace {

#define ASSERT_STATUS(expected, actual) TEST_ASSERT_EQUAL_STRING(to_string(expected), to_string(actual))

SensorResult measure(sim::Ds18b20Model& model) {
    Ds18b20 sensor(model);
    const SensorStatus started = sensor.start_conversion();
    if (started != SensorStatus::kOk) return {started, 0};
    return sensor.read_temperature();
}

void test_crc_vectors() {
    // Maxim application note 27 and the CRC catalogue check values.
    const uint8_t rom[] = {0x02, 0x1C, 0xB8, 0x01, 0x00, 0x00, 0x00};
    TEST_ASSERT_EQUAL_HEX8(0xA2, crc8_maxim(rom, sizeof rom));
    TEST_ASSERT_EQUAL_HEX32(0xCBF43926, crc32("123456789", 9));
}

void test_datasheet_temperatures() {
    sim::Ds18b20Model model;
    const struct {
        MilliC set;
        MilliC read;
    } rows[] = {{125000, 125000}, {25063, 25062}, {500, 500}, {0, 0}, {-500, -500}, {-25063, -25062}, {-55000, -55000}};
    for (const auto& row : rows) {
        model.set_temperature(row.set);
        const SensorResult r = measure(model);
        ASSERT_STATUS(SensorStatus::kOk, r.status);
        TEST_ASSERT_EQUAL_INT32(row.read, r.temp);
    }
}

void test_transient_crc_error_is_retried() {
    sim::Ds18b20Model model;
    model.set_temperature(5000);
    model.corrupt_next_reads(Ds18b20::kReadAttempts - 1);
    const SensorResult r = measure(model);
    ASSERT_STATUS(SensorStatus::kOk, r.status);
    TEST_ASSERT_EQUAL_INT32(5000, r.temp);

    model.corrupt_next_reads(Ds18b20::kReadAttempts);
    ASSERT_STATUS(SensorStatus::kCrcMismatch, measure(model).status);
}

void test_wiring_faults() {
    sim::Ds18b20Model model;
    model.set_fault(Fault::kDisconnected);
    ASSERT_STATUS(SensorStatus::kNoDevice, measure(model).status);
    model.set_fault(Fault::kShorted);
    ASSERT_STATUS(SensorStatus::kBusShorted, measure(model).status);
    model.set_fault(Fault::kShortedInWrite);
    ASSERT_STATUS(SensorStatus::kBusShorted, measure(model).status);
    // All zeros pass the CRC and would read as 0.0 C, a plausible temperature.
    model.set_fault(Fault::kShortedInRead);
    ASSERT_STATUS(SensorStatus::kBusShorted, measure(model).status);
    model.set_fault(Fault::kNoisy);
    ASSERT_STATUS(SensorStatus::kCrcMismatch, measure(model).status);
}

struct Validator {
    SampleValidator v;
    Config config;
    uint64_t now_ms = 0;

    SensorStatus at(uint64_t step_s, MilliC temp) {
        now_ms += step_s * 1000;
        return v.check({SensorStatus::kOk, temp}, now_ms, config).status;
    }
};

void test_power_on_value_after_brownout() {
    sim::Ds18b20Model model;
    Validator v;
    model.set_temperature(4000);
    ASSERT_STATUS(SensorStatus::kOk, v.at(60, measure(model).temp));
    model.power_on(1);
    const SensorResult r = measure(model);
    TEST_ASSERT_EQUAL_INT32(85000, r.temp);  // the driver cannot tell
    ASSERT_STATUS(SensorStatus::kPowerOnValue, v.at(60, r.temp));
    ASSERT_STATUS(SensorStatus::kOk, v.at(60, measure(model).temp));
}

void test_real_85_degrees_is_accepted() {
    Validator v;
    v.config.high = 90000;
    v.config.range_max = 125000;
    ASSERT_STATUS(SensorStatus::kPowerOnValue, v.at(60, 85000));
    ASSERT_STATUS(SensorStatus::kOk, v.at(60, 80000));
    ASSERT_STATUS(SensorStatus::kOk, v.at(60, 85000));
}

void test_out_of_range() {
    Validator v;
    ASSERT_STATUS(SensorStatus::kOk, v.at(60, 4000));
    ASSERT_STATUS(SensorStatus::kOutOfRange, v.at(60, 60001));
    ASSERT_STATUS(SensorStatus::kOutOfRange, v.at(60, -40001));
}

void test_single_spike_is_rejected() {
    Validator v;
    ASSERT_STATUS(SensorStatus::kOk, v.at(60, 4000));
    ASSERT_STATUS(SensorStatus::kImplausibleRate, v.at(60, 30000));
    ASSERT_STATUS(SensorStatus::kOk, v.at(60, 4100));
    // Scattered spikes never add up to an accepted level.
    for (int i = 0; i < 10; ++i) {
        ASSERT_STATUS(SensorStatus::kImplausibleRate, v.at(1, i % 2 ? 40000 : 20000));
    }
}

void test_real_step_is_accepted_after_three_samples() {
    Validator v;
    ASSERT_STATUS(SensorStatus::kOk, v.at(60, 4000));
    ASSERT_STATUS(SensorStatus::kImplausibleRate, v.at(60, 25000));
    ASSERT_STATUS(SensorStatus::kImplausibleRate, v.at(60, 25200));
    ASSERT_STATUS(SensorStatus::kOk, v.at(60, 25100));
    ASSERT_STATUS(SensorStatus::kOk, v.at(60, 25300));
}

void test_rate_uses_elapsed_time() {
    Validator v;  // 10 C per minute
    ASSERT_STATUS(SensorStatus::kOk, v.at(60, 4000));
    ASSERT_STATUS(SensorStatus::kOk, v.at(180, 30000));
    ASSERT_STATUS(SensorStatus::kOk, v.at(1, 30500));  // noise margin
    ASSERT_STATUS(SensorStatus::kImplausibleRate, v.at(1, 32000));
}

void test_frozen_sensor() {
    sim::Ds18b20Model model;
    Validator v;
    v.config.stuck_after_s = 3600;
    model.set_temperature(4000);
    ASSERT_STATUS(SensorStatus::kOk, v.at(60, measure(model).temp));
    model.set_fault(Fault::kFrozen);
    for (int i = 1; i < 60; ++i) {
        model.set_temperature(4000 + i * 100);
        ASSERT_STATUS(SensorStatus::kOk, v.at(60, measure(model).temp));
    }
    ASSERT_STATUS(SensorStatus::kStuck, v.at(60, measure(model).temp));
    ASSERT_STATUS(SensorStatus::kStuck, v.at(60, measure(model).temp));
    model.set_fault(Fault::kNone);
    ASSERT_STATUS(SensorStatus::kOk, v.at(60, measure(model).temp));
}

void test_healthy_simulated_sensor_is_never_stuck() {
    sim::Ds18b20Model model;
    Validator v;
    v.config.stuck_after_s = 120;
    model.set_ripple(63);
    for (int i = 0; i < 20; ++i) ASSERT_STATUS(SensorStatus::kOk, v.at(60, measure(model).temp));
    model.set_fault(Fault::kFrozen);
    for (int i = 0; i < 3; ++i) v.at(60, measure(model).temp);
    ASSERT_STATUS(SensorStatus::kStuck, v.at(60, measure(model).temp));
    model.set_fault(Fault::kNone);
    for (int i = 0; i < 2; ++i) v.at(60, measure(model).temp);
    for (int i = 0; i < 20; ++i) ASSERT_STATUS(SensorStatus::kOk, v.at(60, measure(model).temp));
}

void test_stuck_check_can_be_disabled() {
    Validator v;
    v.config.stuck_after_s = 0;
    for (int i = 0; i < 5000; ++i) ASSERT_STATUS(SensorStatus::kOk, v.at(60, 4000));
}

}  // namespace

void setUp() {}
void tearDown() {}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_crc_vectors);
    RUN_TEST(test_datasheet_temperatures);
    RUN_TEST(test_transient_crc_error_is_retried);
    RUN_TEST(test_wiring_faults);
    RUN_TEST(test_power_on_value_after_brownout);
    RUN_TEST(test_real_85_degrees_is_accepted);
    RUN_TEST(test_out_of_range);
    RUN_TEST(test_single_spike_is_rejected);
    RUN_TEST(test_real_step_is_accepted_after_three_samples);
    RUN_TEST(test_rate_uses_elapsed_time);
    RUN_TEST(test_frozen_sensor);
    RUN_TEST(test_healthy_simulated_sensor_is_never_stuck);
    RUN_TEST(test_stuck_check_can_be_disabled);
    return UNITY_END();
}
