// Cuts the power at every flash write and erase of a scenario, in every way the
// model knows, restarts, and checks what the receiver ends up with.

#include <unity.h>

#include <array>
#include <memory>
#include <set>
#include <string>

#include "coldcore/monitor.hpp"
#include "world.hpp"

// Every power cut is an exception. On Linux this check then searches its shadow
// stack after each of the 130,000 exceptions, which takes minutes. The other
// native tests run with it.
extern "C" const char* __asan_default_options() { return "detect_stack_use_after_return=0"; }

using namespace csm;
using namespace csm::test;

namespace {

constexpr uint64_t kIntervalMs = 60000;
constexpr int64_t kEpochMs = 1790000000000;
constexpr int kSamples = 300;

Config config() {
    Config c;
    c.delay_s = 300;
    c.stuck_after_s = 0;
    return c;
}

// One high excursion, a door opening that is too short for an alert, one loss of
// the sensor, one low excursion.
SensorResult truth(int i) {
    if (i >= 40 && i < 90) return {SensorStatus::kOk, 9000 + i};
    if (i >= 100 && i < 103) return {SensorStatus::kOk, 9000 + i};
    if (i >= 130 && i < 150) return {SensorStatus::kNoDevice, 0};
    if (i >= 200 && i < 240) return {SensorStatus::kOk, 1000 + i};
    return {SensorStatus::kOk, 4000 + i};
}

// From here on the delay is so short that the door opening would raise an alert,
// if it were judged again.
constexpr int kDelayShortenedAt = 110;

bool broker_reachable(int i) { return (i / 35) % 2 == 1; }

struct Outcome {
    std::set<int> stored;  // samples for which the device reported success
    uint64_t operations = 0;
};

// Runs the scenario. `next_cut` is asked for the next operation to interrupt
// after every start.
template <typename NextCut>
Outcome run(World& world, NextCut next_cut, bool settings_first = false) {
    Outcome out;
    std::unique_ptr<Device> device;
    // What the settings partition holds.
    Config saved = config();
    uint64_t started_ms = 0;
    int i = 0;
    bool finished = false;
    while (!finished) {
        next_cut(world.power);
        try {
            device = std::make_unique<Device>(world, saved);
            started_ms = static_cast<uint64_t>(i) * kIntervalMs;
            for (; i < kSamples; ++i) {
                const uint64_t up_ms = static_cast<uint64_t>(i) * kIntervalMs - started_ms + 1000;
                const bool online = broker_reachable(i);
                if (i >= kDelayShortenedAt && saved.delay_s != 0) {
                    // Settings and event log are written by different tasks, in
                    // either order.
                    Config changed = saved;
                    changed.delay_s = 0;
                    if (settings_first) saved = changed;
                    device->monitor.set_config(changed, up_ms);
                    saved = changed;
                }
                if (online) {
                    device->monitor.on_time_sync(up_ms, kEpochMs + static_cast<int64_t>(started_ms + up_ms));
                }
                if (device->monitor.on_sample(truth(i), up_ms)) out.stored.insert(i);
                if (online) device->pump(up_ms);
            }
            device->pump(kSamples * kIntervalMs * 2);
            finished = true;
        } catch (const PowerCut&) {
            world.power.disarm();
            // The interrupted sample is over; the next one is due.
            if (i < kSamples) ++i;
        }
    }
    out.operations = world.power.operations();
    return out;
}

void check(const World& world, const Outcome& outcome, const char* where) {
    const Broker& b = world.broker;
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, b.conflicts, where);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, world.reading_flash.illegal_writes, where);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, world.event_flash.illegal_writes, where);

    // The numbering has no holes, so the receiver can prove completeness.
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(b.readings.size(), b.readings.rbegin()->first, where);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(b.events.size(), b.events.rbegin()->first, where);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32_MESSAGE(outcome.stored.size(), b.readings.size(), where);

    // Every stored sample arrived with its own value.
    std::multiset<std::string> values;
    for (const auto& [seq, text] : b.readings) values.insert(text.substr(text.find("\"sim\"")));
    for (const int i : outcome.stored) {
        const SensorResult t = truth(i);
        char expected[64];
        if (t.status == SensorStatus::kOk) {
            std::snprintf(expected, sizeof expected, "\"sim\":true,\"temp_c\":%d.%03d}", static_cast<int>(t.temp / 1000),
                          static_cast<int>(t.temp % 1000));
        } else {
            std::snprintf(expected, sizeof expected, "\"sim\":true,\"fault\":\"%s\"}", to_string(t.status));
        }
        const auto it = values.find(expected);
        TEST_ASSERT_TRUE_MESSAGE(it != values.end(), expected);
        values.erase(it);
    }

    // Each condition was raised once and cleared once.
    for (const char* name : {"high", "low", "sensor_fault"}) {
        TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, b.count_events(std::string("\"raised\":[\"") + name + "\"]"), where);
        TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, b.count_events(std::string("\"cleared\":[\"") + name + "\"]"), where);
    }
}

void test_uninterrupted_run() {
    World world;
    const Outcome outcome = run(world, [](PowerSupply&) {});
    TEST_ASSERT_EQUAL_UINT32(kSamples, outcome.stored.size());
    check(world, outcome, "uninterrupted");
}

void test_cut_at_every_flash_operation() {
    uint64_t operations;
    {
        World world;
        operations = run(world, [](PowerSupply&) {}).operations;
    }
    uint32_t runs = 0;
    for (uint64_t cut = 1; cut <= operations; ++cut) {
        for (int tear = 0; tear < PowerSupply::kTears; ++tear) {
            World world;
            bool armed = false;
            const bool settings_first = tear % 2 == 0;
            const Outcome outcome = run(world, [&](PowerSupply& power) {
                if (!armed) power.cut_at(cut, static_cast<PowerSupply::Tear>(tear));
                armed = true;
            }, settings_first);
            char where[48];
            std::snprintf(where, sizeof where, "operation %u, tear %d", static_cast<unsigned>(cut), tear);
            TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, world.boots, where);
            check(world, outcome, where);
            ++runs;
        }
    }
    char line[96];
    std::snprintf(line, sizeof line, "%u flash operations, %u interrupted runs",
                  static_cast<unsigned>(operations), static_cast<unsigned>(runs));
    TEST_MESSAGE(line);
}

// The next cut may hit the recovery from the previous one.
void test_repeated_cuts() {
    uint32_t boots = 0;
    for (uint32_t seed = 1; seed <= 1500; ++seed) {
        World world;
        std::minstd_rand random(seed);
        const uint32_t spread = 2 + seed % 60;
        const Outcome outcome = run(world, [&](PowerSupply& power) {
            const auto tear = static_cast<PowerSupply::Tear>(random() % PowerSupply::kTears);
            power.cut_at(power.operations() + 1 + random() % spread, tear);
            if (world.boots > 20000) {
                TEST_FAIL_MESSAGE("no progress: the device restarts for ever");
            }
        }, seed % 2 == 0);
        char where[32];
        std::snprintf(where, sizeof where, "seed %u", static_cast<unsigned>(seed));
        // With very frequent cuts few samples survive and an excursion can be
        // missed altogether, so only the delivery guarantees are checked.
        if (spread >= 20) {
            check(world, outcome, where);
        } else {
            TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, world.broker.conflicts, where);
            TEST_ASSERT_GREATER_OR_EQUAL_UINT32_MESSAGE(outcome.stored.size(), world.broker.readings.size(), where);
        }
        boots += world.boots;
    }
    char line[64];
    std::snprintf(line, sizeof line, "%u restarts", static_cast<unsigned>(boots));
    TEST_MESSAGE(line);
}

// The ring wraps here, so erases hit sectors that still hold records.
void test_cut_while_overwriting() {
    constexpr uint32_t kPayload = 20;
    constexpr uint32_t kRecords = 127 * 5;
    using Payload = std::array<uint8_t, kPayload>;
    const auto payload_for = [](uint32_t seq) {
        Payload p{};
        for (size_t i = 0; i < p.size(); ++i) p[i] = static_cast<uint8_t>(seq * 13 + i);
        return p;
    };
    StdLock lock;
    std::array<FlashLog::Sector, 8> table;
    for (uint64_t cut = 1;; ++cut) {
        bool interrupted = false;
        for (int tear = 0; tear < PowerSupply::kTears; ++tear) {
            PowerSupply power;
            SimFlash flash(3, power, static_cast<uint32_t>(cut));
            power.cut_at(cut, static_cast<PowerSupply::Tear>(tear));
            uint32_t confirmed = 0;
            try {
                FlashLog log(lock, kPayload, table);
                log.mount(flash, 1);
                for (uint32_t seq = 1; seq <= kRecords; ++seq) {
                    confirmed = log.append(payload_for(seq).data());
                    if (seq % 3 == 0) log.ack(seq);
                }
            } catch (const PowerCut&) {
                interrupted = true;
            }
            power.disarm();
            FlashLog log(lock, kPayload, table);
            log.mount(flash, 2);
            // At most the interrupted record is new, and no number is lost.
            TEST_ASSERT_UINT32_WITHIN(1, confirmed + 1, log.next_seq());
            TEST_ASSERT_GREATER_OR_EQUAL_UINT32(confirmed + 1, log.next_seq());
            Payload p;
            uint32_t expected = log.oldest_seq();
            TEST_ASSERT_TRUE(expected <= 1 || log.next_seq() - expected >= 127);
            for (uint32_t seq = expected; seq < log.next_seq(); ++seq) {
                if (seq + 2 * 127 > log.next_seq()) {
                    // The sector being erased may be partly gone, the two
                    // others must be intact.
                    const bool readable = log.read(seq, p.data());
                    if (seq + 127 >= log.next_seq()) TEST_ASSERT_TRUE(readable);
                    if (readable) TEST_ASSERT_TRUE(p == payload_for(seq));
                }
            }
            const uint32_t next = log.next_seq();
            TEST_ASSERT_EQUAL_UINT32(next, log.append(payload_for(next).data()));
            TEST_ASSERT_EQUAL_UINT32(0, flash.illegal_writes);
        }
        if (!interrupted) break;
    }
}

}  // namespace

void setUp() {}
void tearDown() {}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_uninterrupted_run);
    RUN_TEST(test_cut_at_every_flash_operation);
    RUN_TEST(test_repeated_cuts);
    RUN_TEST(test_cut_while_overwriting);
    return UNITY_END();
}
