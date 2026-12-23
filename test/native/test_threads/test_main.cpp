// One thread appends, one delivers, one reads statistics, as the tasks on the
// device do. Built with ThreadSanitizer.

#include <unity.h>

#include <array>
#include <atomic>
#include <cstring>
#include <thread>

#include "coldcore/flash_log.hpp"
#include "sim_flash.hpp"

using namespace csm;
using namespace csm::test;

namespace {

void test_append_while_delivering() {
    constexpr uint32_t kRecords = 20000;
    PowerSupply power;
    SimFlash flash(256, power);
    StdLock lock;
    std::array<FlashLog::Sector, 256> table;
    FlashLog log(lock, 20, table);
    TEST_ASSERT_TRUE(log.mount(flash, 1));

    std::atomic<bool> done{false};
    std::thread sampler([&] {
        std::array<uint8_t, 20> payload{};
        for (uint32_t i = 1; i <= kRecords; ++i) {
            std::memcpy(payload.data(), &i, sizeof i);
            if (log.append(payload.data()) != i) std::abort();
        }
        done = true;
    });
    std::thread observer([&] {
        while (!done) {
            const auto s = log.stats();
            if (s.next_seq < s.oldest_seq || s.pending > s.next_seq) std::abort();
        }
    });

    uint32_t delivered = 0;
    uint32_t cursor = 0;
    while (delivered < kRecords) {
        std::array<uint8_t, 20> payload{};
        const uint32_t seq = log.next_pending(cursor, payload.data());
        if (seq == 0) continue;
        uint32_t value;
        std::memcpy(&value, payload.data(), sizeof value);
        TEST_ASSERT_EQUAL_UINT32(seq, value);
        TEST_ASSERT_EQUAL_UINT32(delivered + 1, seq);
        TEST_ASSERT_TRUE(log.ack(seq));
        ++delivered;
        cursor = seq + 1;
    }
    sampler.join();
    observer.join();
    TEST_ASSERT_EQUAL_UINT32(0, log.stats().pending);
    TEST_ASSERT_EQUAL_UINT32(0, flash.illegal_writes);
}

}  // namespace

void setUp() {}
void tearDown() {}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_append_while_delivering);
    return UNITY_END();
}
