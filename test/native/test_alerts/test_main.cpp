#include <unity.h>

#include "coldcore/alert_engine.hpp"
#include "coldcore/config.hpp"

using namespace csm;

namespace {

constexpr uint8_t kHigh = mask_of(Condition::kHigh);
constexpr uint8_t kLow = mask_of(Condition::kLow);
constexpr uint8_t kFault = mask_of(Condition::kSensorFault);

// Feeds one sample per minute. Limits 2..8 C, hysteresis 0.5 C, delay 5 min.
struct Rules {
    Config config;
    AlertState state;
    uint32_t next_id = 1;
    uint32_t raises = 0;

    Rules() { config.delay_s = 300; }

    Transitions step(const Reading& r, uint32_t elapsed_s = 60) {
        const Transitions t = evaluate_alerts(r, elapsed_s, config, state);
        for (size_t i = 0; i < kConditions; ++i) {
            if (t.raised & (1u << i)) {
                state.raise_id[i] = next_id++;
                ++raises;
            }
        }
        return t;
    }
    Transitions temp(MilliC t, uint32_t elapsed_s = 60) {
        Reading r;
        r.temp = t;
        return step(r, elapsed_s);
    }
    Transitions fault(uint32_t elapsed_s = 60) {
        Reading r;
        r.status = SensorStatus::kNoDevice;
        return step(r, elapsed_s);
    }
};

void test_door_opening_raises_nothing() {
    Rules r;
    for (int opening = 0; opening < 20; ++opening) {
        for (const MilliC t : {4000, 9000, 10000, 9000, 7600}) TEST_ASSERT_FALSE(r.temp(t).any());
        TEST_ASSERT_FALSE(r.temp(7500).any());
    }
}

void test_raised_once_after_delay() {
    Rules r;
    r.temp(4000);
    for (int minute = 0; minute < 5; ++minute) TEST_ASSERT_FALSE(r.temp(9000).any());
    TEST_ASSERT_EQUAL_HEX8(kHigh, r.temp(9000).raised);
    for (int minute = 0; minute < 100; ++minute) TEST_ASSERT_FALSE(r.temp(9000 + minute).any());
    TEST_ASSERT_EQUAL_INT32(9099, r.state.peak[0]);
}

void test_limit_itself_is_allowed() {
    Rules r;
    r.config.delay_s = 0;
    TEST_ASSERT_FALSE(r.temp(8000).any());
    TEST_ASSERT_FALSE(r.temp(2000).any());
    TEST_ASSERT_EQUAL_HEX8(kHigh, r.temp(8001).raised);
}

void test_hovering_around_the_limit_still_raises() {
    Rules r;
    uint8_t raised = 0;
    for (int minute = 0; minute < 8; ++minute) raised |= r.temp(minute % 2 ? 7900 : 8100).raised;
    TEST_ASSERT_EQUAL_HEX8(kHigh, raised);
}

void test_hysteresis_and_reraise() {
    Rules r;
    r.config.delay_s = 0;
    TEST_ASSERT_EQUAL_HEX8(kHigh, r.temp(8500).raised);
    TEST_ASSERT_FALSE(r.temp(7501).any());
    TEST_ASSERT_FALSE(r.temp(8500).any());
    const Transitions t = r.temp(7500);
    TEST_ASSERT_EQUAL_HEX8(kHigh, t.cleared);
    TEST_ASSERT_FALSE(r.state.active(Condition::kHigh));
    TEST_ASSERT_EQUAL_HEX8(kHigh, r.temp(8500).raised);
    TEST_ASSERT_EQUAL_UINT32(2, r.state.raise_id[0]);
}

void test_low_limit_mirrors_high() {
    Rules r;
    for (int minute = 0; minute < 5; ++minute) TEST_ASSERT_FALSE(r.temp(1000 - minute).any());
    TEST_ASSERT_EQUAL_HEX8(kLow, r.temp(1500).raised);
    TEST_ASSERT_EQUAL_INT32(996, r.state.peak[1]);
    TEST_ASSERT_FALSE(r.temp(2499).any());
    TEST_ASSERT_EQUAL_HEX8(kLow, r.temp(2500).cleared);
}

void test_fault_does_not_clear_or_hide_an_excursion() {
    Rules r;
    r.config.delay_s = 0;
    r.temp(9000);
    TEST_ASSERT_FALSE(r.fault().any());
    TEST_ASSERT_FALSE(r.fault().any());
    TEST_ASSERT_EQUAL_HEX8(kFault, r.fault().raised);
    TEST_ASSERT_TRUE(r.state.active(Condition::kHigh));
    TEST_ASSERT_FALSE(r.temp(9000).any());
    TEST_ASSERT_FALSE(r.temp(9000).any());
    TEST_ASSERT_EQUAL_HEX8(kFault, r.temp(9000).cleared);
    TEST_ASSERT_TRUE(r.state.active(Condition::kHigh));
}

void test_excursion_clock_runs_through_a_fault() {
    Rules r;
    r.temp(9000);
    for (int minute = 0; minute < 6; ++minute) TEST_ASSERT_EQUAL_HEX8(0, r.fault().raised & kHigh);
    TEST_ASSERT_EQUAL_HEX8(kHigh, r.temp(9000).raised);
}

void test_intermittent_contact_does_not_flood() {
    Rules r;
    for (int i = 0; i < 100; ++i) i % 3 == 2 ? r.temp(4000) : r.fault();
    TEST_ASSERT_EQUAL_UINT32(0, r.raises);
    for (int i = 0; i < 100; ++i) i % 4 == 3 ? r.temp(4000) : r.fault();
    TEST_ASSERT_EQUAL_UINT32(1, r.raises);
}

void test_two_conditions_in_one_sample() {
    Rules r;
    r.temp(9000);
    for (int i = 0; i < 5; ++i) r.fault();
    r.temp(9000, 0);
    r.temp(9000, 0);
    const Transitions t = r.temp(9000);
    TEST_ASSERT_EQUAL_HEX8(kFault, t.cleared);
    TEST_ASSERT_EQUAL_HEX8(0, t.raised);
    TEST_ASSERT_TRUE(r.state.active(Condition::kHigh));

    r = Rules{};
    r.config.fault_samples = 1;
    r.config.delay_s = 60;
    r.temp(9000);
    r.fault();
    const Transitions both = r.temp(9000);
    TEST_ASSERT_EQUAL_HEX8(kFault, both.cleared);
    TEST_ASSERT_EQUAL_HEX8(kHigh, both.raised);
}

void test_week_long_excursion_does_not_overflow() {
    Rules r;
    r.config.delay_s = 43200;
    r.config.interval_s = 60;
    for (int minute = 0; minute < 7 * 24 * 60; ++minute) r.temp(9000);
    TEST_ASSERT_EQUAL_UINT32(1, r.raises);
    TEST_ASSERT_EQUAL_UINT16(UINT16_MAX, r.state.progress[0]);
    TEST_ASSERT_EQUAL_HEX8(kHigh, r.temp(4000).cleared);
}

void test_tighter_limits_apply_to_the_next_sample() {
    Rules r;
    r.config.delay_s = 0;
    TEST_ASSERT_FALSE(r.temp(7000).any());
    r.config.high = 6000;
    TEST_ASSERT_EQUAL_HEX8(kHigh, r.temp(7000).raised);
    r.config.high = 8000;
    TEST_ASSERT_EQUAL_HEX8(kHigh, r.temp(7000).cleared);
}

}  // namespace

void setUp() {}
void tearDown() {}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_door_opening_raises_nothing);
    RUN_TEST(test_raised_once_after_delay);
    RUN_TEST(test_limit_itself_is_allowed);
    RUN_TEST(test_hovering_around_the_limit_still_raises);
    RUN_TEST(test_hysteresis_and_reraise);
    RUN_TEST(test_low_limit_mirrors_high);
    RUN_TEST(test_fault_does_not_clear_or_hide_an_excursion);
    RUN_TEST(test_excursion_clock_runs_through_a_fault);
    RUN_TEST(test_intermittent_contact_does_not_flood);
    RUN_TEST(test_two_conditions_in_one_sample);
    RUN_TEST(test_week_long_excursion_does_not_overflow);
    RUN_TEST(test_tighter_limits_apply_to_the_next_sample);
    return UNITY_END();
}
