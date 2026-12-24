#include <unity.h>

#include <memory>

#include "coldcore/monitor.hpp"
#include "coldcore/uplink.hpp"
#include "world.hpp"

using namespace csm;
using namespace csm::test;

namespace {

constexpr int64_t kEpochMs = 1790000000000;

struct Rig {
    World world;
    Config config;
    std::unique_ptr<Device> d;
    uint64_t up_ms = 0;

    explicit Rig(uint32_t delay_s = 300, uint32_t reading_sectors = 6) : world(reading_sectors) {
        config.delay_s = delay_s;
        config.stuck_after_s = 0;
        restart();
    }
    void restart() {
        d = std::make_unique<Device>(world, config);
        up_ms = 0;
    }
    void minutes(int n, MilliC temp) {
        for (int i = 0; i < n; ++i) {
            up_ms += 60000;
            d->monitor.on_sample({SensorStatus::kOk, temp + i % 2 * 62}, up_ms);
        }
    }
    Broker& deliver() {
        d->pump(up_ms);
        return world.broker;
    }
};

void test_active_alert_survives_restart_and_is_not_raised_again() {
    Rig r;
    r.minutes(10, 9000);
    TEST_ASSERT_TRUE(r.d->monitor.alerts().active(Condition::kHigh));
    const uint32_t id = r.d->monitor.alerts().raise_id[0];
    for (int i = 0; i < 5; ++i) {
        r.restart();
        TEST_ASSERT_EQUAL_UINT32(id, r.d->monitor.alerts().raise_id[0]);
        r.minutes(10, 9000);
    }
    r.minutes(1, 4000);
    TEST_ASSERT_EQUAL_UINT32(1, r.deliver().count_events("\"raised\":[\"high\"]"));
    TEST_ASSERT_EQUAL_UINT32(1, r.world.broker.count_events("\"cleared\":[\"high\"]"));
}

void test_pending_excursion_continues_across_restarts() {
    // A device that restarts more often than the alert delay must still raise.
    Rig r(300);
    for (int boot = 0; boot < 4; ++boot) {
        r.minutes(3, 9000);
        r.restart();
    }
    TEST_ASSERT_TRUE(r.d->monitor.alerts().active(Condition::kHigh));
    TEST_ASSERT_EQUAL_UINT32(1, r.deliver().count_events("\"raised\":[\"high\"]"));
}

void test_outage_length_counts_if_the_clock_was_known() {
    Rig r(3600);
    r.d->monitor.on_time_sync(1000, kEpochMs);
    r.minutes(2, 9000);
    r.restart();
    r.d->monitor.on_time_sync(1000, kEpochMs + 2 * 3600 * 1000);
    r.minutes(1, 9000);
    TEST_ASSERT_TRUE(r.d->monitor.alerts().active(Condition::kHigh));

    Rig unknown(3600);
    unknown.minutes(2, 9000);
    unknown.restart();
    unknown.minutes(1, 9000);
    TEST_ASSERT_FALSE(unknown.d->monitor.alerts().active(Condition::kHigh));
}

void test_outage_does_not_count_if_the_first_reading_comes_before_the_clock() {
    // The order in the firmware: it samples at once and starts the network last.
    Rig r(3600);
    r.d->monitor.on_time_sync(1000, kEpochMs);
    r.minutes(2, 9000);
    r.restart();
    r.minutes(1, 9000);
    r.d->monitor.on_time_sync(61000, kEpochMs + 2 * 3600 * 1000);
    r.minutes(58, 9000);
    TEST_ASSERT_FALSE(r.d->monitor.alerts().active(Condition::kHigh));
    r.minutes(1, 9000);  // 1 minute before the restart, 59 after it
    TEST_ASSERT_TRUE(r.d->monitor.alerts().active(Condition::kHigh));
}

void test_reading_without_its_event_is_made_good_at_restart() {
    Rig r(0);
    r.minutes(1, 4000);
    // The reading reaches flash, then the power fails on the first write of the
    // event.
    r.world.power.cut_at(r.world.power.operations() + 2, PowerSupply::Tear::kNotStarted);
    bool cut = false;
    try {
        r.minutes(1, 9000);
    } catch (const PowerCut&) {
        cut = true;
    }
    TEST_ASSERT_TRUE(cut);
    r.world.power.disarm();
    TEST_ASSERT_EQUAL_UINT32(2, r.d->events.next_seq());  // 1 is the first configuration
    r.restart();
    TEST_ASSERT_TRUE(r.d->monitor.alerts().active(Condition::kHigh));
    TEST_ASSERT_EQUAL_UINT32(1, r.deliver().count_events("\"reading\":2,\"type\":\"alert\",\"raised\":[\"high\"],\"cleared\":[],\"active\":[\"high\"]"));
}

void test_replay_is_bounded() {
    Rig r(300, 64);
    r.minutes(5000, 4000);
    r.restart();
    TEST_ASSERT_EQUAL_UINT32(kMaxReplay, r.d->replayed);
}

void test_losing_the_readings_partition_keeps_the_alert() {
    Rig r;
    r.minutes(200, 4000);
    r.minutes(10, 9000);
    for (uint8_t& cell : r.world.reading_flash.cells()) cell = 0x5A;
    r.restart();
    TEST_ASSERT_TRUE(r.d->monitor.alerts().active(Condition::kHigh));
    r.minutes(3, 9000);
    r.restart();
    TEST_ASSERT_EQUAL_UINT32(3, r.d->replayed);
    r.minutes(1, 4000);
    TEST_ASSERT_FALSE(r.d->monitor.alerts().active(Condition::kHigh));
}

void test_losing_the_events_partition_raises_again() {
    Rig r;
    r.minutes(10, 9000);
    for (uint8_t& cell : r.world.event_flash.cells()) cell = 0xA5;
    r.restart();
    TEST_ASSERT_TRUE(r.d->monitor.alerts().active(Condition::kHigh));
    TEST_ASSERT_EQUAL_UINT32(1, r.deliver().count_events("\"raised\":[\"high\"]"));
}

void test_boot_number_never_repeats() {
    Rig r;
    r.minutes(1, 4000);
    TEST_ASSERT_EQUAL_UINT32(1, r.d->boot);
    r.restart();
    TEST_ASSERT_EQUAL_UINT32(2, r.d->boot);
    r.d->monitor.on_time_sync(1000, kEpochMs);  // only an event, no reading
    r.restart();
    TEST_ASSERT_EQUAL_UINT32(3, r.d->boot);
}

void test_readings_before_and_after_time_sync() {
    Rig r;
    r.minutes(1, 4000);
    r.d->monitor.on_time_sync(90000, kEpochMs);
    r.minutes(1, 4000);
    Broker& b = r.deliver();
    TEST_ASSERT_EQUAL(std::string::npos, b.readings.at(1).find("\"ts\""));
    TEST_ASSERT_NOT_EQUAL(std::string::npos, b.readings.at(2).find("\"ts\":1790000030"));
    // The receiver dates reading 1 with this event.
    TEST_ASSERT_NOT_EQUAL(std::string::npos, b.events.at(2).find("\"up_ms\":90000,\"ts\":1790000000"));
}

void test_clock_steps() {
    Rig r;
    r.d->monitor.on_time_sync(1000, 0);  // server without valid time
    TEST_ASSERT_EQUAL_UINT32(2, r.d->events.next_seq());
    r.d->monitor.on_time_sync(1000, kEpochMs);
    r.d->monitor.on_time_sync(11000, kEpochMs + 10000 + 1500);  // drift: no event
    TEST_ASSERT_EQUAL_UINT32(3, r.d->events.next_seq());
    r.d->monitor.on_time_sync(21000, kEpochMs + 20000 - 3600 * 1000);
    TEST_ASSERT_EQUAL_UINT32(1, r.deliver().count_events("\"step_s\":-3601"));
}

// The receiver must not date readings anew that were taken under a clock which
// a second answer had confirmed. One wrong answer would shift the whole boot.
void test_a_step_says_whether_the_clock_before_was_confirmed() {
    constexpr int64_t kHourMs = 3600 * 1000;
    Rig r;
    r.d->monitor.on_time_sync(0, kEpochMs);
    r.d->monitor.on_time_sync(kHourMs, kEpochMs + kHourMs);
    r.d->monitor.on_time_sync(2 * kHourMs, kEpochMs + 3 * kHourMs);  // wrong
    r.d->monitor.on_time_sync(3 * kHourMs, kEpochMs + 3 * kHourMs);  // right again
    Broker& b = r.deliver();
    TEST_ASSERT_EQUAL_UINT32(3, b.count_events("\"type\":\"time\""));
    TEST_ASSERT_EQUAL_UINT32(1, b.count_events("\"was_confirmed\""));
    TEST_ASSERT_EQUAL_UINT32(1, b.count_events("\"step_s\":3600,\"was_confirmed\":true"));
    TEST_ASSERT_EQUAL_UINT32(1, b.count_events("\"step_s\":-3600"));
}

void test_drift_of_a_long_outage_is_not_a_step() {
    constexpr uint64_t kMonthMs = 30ull * 86400 * 1000;
    Rig r;
    r.d->monitor.on_time_sync(0, kEpochMs);
    // 20 ppm in a month without a time server.
    r.d->monitor.on_time_sync(kMonthMs, kEpochMs + static_cast<int64_t>(kMonthMs) - 51840);
    TEST_ASSERT_EQUAL_UINT32(1, r.deliver().count_events("\"type\":\"time\""));
    TEST_ASSERT_EQUAL_UINT32((kEpochMs + static_cast<int64_t>(kMonthMs) - 51840) / 1000, r.d->monitor.epoch_s(kMonthMs));
    // The same difference after an hour means that one of the two was wrong.
    r.d->monitor.on_time_sync(kMonthMs + 3600000, kEpochMs + static_cast<int64_t>(kMonthMs) + 3600000);
    TEST_ASSERT_EQUAL_UINT32(1, r.deliver().count_events("\"step_s\":51"));
}

// Boot numbers start again after the flash was erased. The receiver needs the
// log id to know which readings a time event belongs to.
void test_events_name_the_readings_log() {
    Rig r;
    r.minutes(1, 4000);
    r.d->monitor.on_time_sync(r.up_ms, kEpochMs);
    char expected[64];
    std::snprintf(expected, sizeof expected, "\"readings_log\":\"%08x\",\"reading\":1,\"type\":\"time\"",
                  static_cast<unsigned>(r.d->readings.log_id()));
    TEST_ASSERT_EQUAL_UINT32(1, r.deliver().count_events(expected));
}

void test_clock_step_does_not_disturb_alert_timing() {
    Rig r(300);
    r.d->monitor.on_time_sync(1000, kEpochMs);
    r.minutes(3, 9000);
    r.d->monitor.on_time_sync(r.up_ms, kEpochMs + 7 * 86400 * 1000ll);
    r.minutes(2, 9000);
    TEST_ASSERT_FALSE(r.d->monitor.alerts().active(Condition::kHigh));
    r.minutes(1, 9000);
    TEST_ASSERT_TRUE(r.d->monitor.alerts().active(Condition::kHigh));
}

void test_tighter_limit_does_not_apply_to_readings_before_the_change() {
    Rig r(300);
    r.minutes(600, 6000);
    r.config.high = 5000;
    r.d->monitor.set_config(r.config, r.up_ms);
    r.minutes(1, 6000);
    r.restart();
    TEST_ASSERT_FALSE(r.d->monitor.alerts().active(Condition::kHigh));
    TEST_ASSERT_EQUAL_UINT32(0, r.deliver().count_events("\"raised\":[\"high\"]"));
    // The excursion under the new limit began before the restart.
    r.minutes(5, 6000);
    TEST_ASSERT_FALSE(r.d->monitor.alerts().active(Condition::kHigh));
    r.minutes(1, 6000);
    TEST_ASSERT_TRUE(r.d->monitor.alerts().active(Condition::kHigh));
}

void test_shorter_delay_does_not_apply_to_a_door_opening_before_the_change() {
    Rig r(900);
    r.minutes(10, 4000);
    r.minutes(10, 9000);
    r.minutes(480, 4000);
    r.config.delay_s = 300;
    r.d->monitor.set_config(r.config, r.up_ms);
    r.minutes(1, 4000);
    r.restart();
    TEST_ASSERT_EQUAL_UINT32(0, r.deliver().count_events("\"type\":\"alert\""));
}

// The new configuration is saved, but the device restarts before the sampling
// task has seen it. The same happens if the settings are lost and the defaults
// come back.
void test_configuration_that_changed_during_the_restart() {
    Rig r(300);
    r.minutes(600, 6000);
    r.config.high = 5000;
    r.restart();
    TEST_ASSERT_EQUAL_UINT32(0, r.deliver().count_events("\"type\":\"alert\""));
    r.minutes(7, 6000);
    TEST_ASSERT_EQUAL_UINT32(1, r.deliver().count_events("\"raised\":[\"high\"]"));
}

void test_only_changes_that_matter_later_are_stored() {
    Rig r;
    TEST_ASSERT_EQUAL_UINT32(1, r.deliver().count_events("\"type\":\"config\""));
    r.restart();
    r.config.stuck_after_s = 60;
    r.d->monitor.set_config(r.config, 1000);
    TEST_ASSERT_EQUAL_UINT32(1, r.deliver().count_events("\"type\":\"config\""));
    r.minutes(7, 4000);
    r.config.interval_s = 600;
    r.config.high = 5125;
    r.d->monitor.set_config(r.config, r.up_ms);
    TEST_ASSERT_EQUAL_UINT32(1, r.deliver().count_events("\"reading\":7,\"type\":\"config\","
                                                         "\"high_c\":5.125,\"low_c\":2.000,\"hysteresis_c\":0.500,"
                                                         "\"delay_s\":300,\"fault_samples\":3,\"interval_s\":600}"));
}

// Without the interval the receiver cannot tell a pause from a long interval. A
// configuration event may be gone: the log it named was replaced, or newer events
// have overwritten it.
void test_every_readings_log_has_a_known_interval() {
    Rig r;
    r.minutes(1, 9000);
    for (uint8_t& cell : r.world.reading_flash.cells()) cell = 0x5A;
    r.restart();
    r.restart();
    r.minutes(1, 9000);
    char expected[80];
    std::snprintf(expected, sizeof expected, "\"readings_log\":\"%08x\",\"reading\":0,\"type\":\"config\"",
                  static_cast<unsigned>(r.d->readings.log_id()));
    r.restart();
    r.minutes(1, 9000);
    TEST_ASSERT_EQUAL_UINT32(1, r.deliver().count_events(expected));
    TEST_ASSERT_EQUAL_UINT32(2, r.world.broker.count_events("\"type\":\"config\""));

    r.d->monitor.on_time_sync(1000, kEpochMs);
    r.minutes(10, 9000);
    Broker& b = r.deliver();
    TEST_ASSERT_EQUAL_UINT32(1, b.count_events("\"type\":\"time\""));
    TEST_ASSERT_EQUAL_UINT32(1, b.count_events("\"type\":\"alert\""));
    TEST_ASSERT_EQUAL_UINT32(b.events.size(), b.count_events("\"interval_s\":60}"));
}

void test_dead_flash_does_not_stop_alerting() {
    Rig r(0);
    r.world.reading_flash.fail_writes = r.world.event_flash.fail_writes = true;
    TEST_ASSERT_FALSE(r.d->monitor.on_sample({SensorStatus::kOk, 9000}, 60000));
    TEST_ASSERT_TRUE(r.d->monitor.alerts().active(Condition::kHigh));
    TEST_ASSERT_EQUAL_UINT32(2, r.d->monitor.unsaved_records());
}

}  // namespace

void setUp() {}
void tearDown() {}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_active_alert_survives_restart_and_is_not_raised_again);
    RUN_TEST(test_pending_excursion_continues_across_restarts);
    RUN_TEST(test_outage_length_counts_if_the_clock_was_known);
    RUN_TEST(test_outage_does_not_count_if_the_first_reading_comes_before_the_clock);
    RUN_TEST(test_reading_without_its_event_is_made_good_at_restart);
    RUN_TEST(test_replay_is_bounded);
    RUN_TEST(test_losing_the_readings_partition_keeps_the_alert);
    RUN_TEST(test_losing_the_events_partition_raises_again);
    RUN_TEST(test_boot_number_never_repeats);
    RUN_TEST(test_readings_before_and_after_time_sync);
    RUN_TEST(test_clock_steps);
    RUN_TEST(test_a_step_says_whether_the_clock_before_was_confirmed);
    RUN_TEST(test_drift_of_a_long_outage_is_not_a_step);
    RUN_TEST(test_events_name_the_readings_log);
    RUN_TEST(test_clock_step_does_not_disturb_alert_timing);
    RUN_TEST(test_tighter_limit_does_not_apply_to_readings_before_the_change);
    RUN_TEST(test_shorter_delay_does_not_apply_to_a_door_opening_before_the_change);
    RUN_TEST(test_configuration_that_changed_during_the_restart);
    RUN_TEST(test_only_changes_that_matter_later_are_stored);
    RUN_TEST(test_every_readings_log_has_a_known_interval);
    RUN_TEST(test_dead_flash_does_not_stop_alerting);
    return UNITY_END();
}
